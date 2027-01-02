#include "ast.h"
#include "debuginfo.h"
#include "codegen_utils.h"
#include "errorReporter.h"
#include <llvm/IR/Type.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <algorithm>

// ===== 函数节点 =====
Func::Func(std::unique_ptr<IdentExpr> name, std::unique_ptr<ParamList> params, std::unique_ptr<StmtList> stmts, std::unique_ptr<Expr> return_value, TypeInfo returnType)
    : name(std::move(name))
    , params(std::move(params))
    , stmts(std::move(stmts))
    , return_value(std::move(return_value))
    , returnType(std::move(returnType)) {}

void Func::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Func" << std::endl;
    name->print(indent + 2);
    if (params) {
        params->print(indent + 2);
    }
    stmts->print(indent + 2);
    if (return_value) {
        return_value->print(indent + 2);
    }
}

llvm::Function* Func::declare(CodeGenContext& ctx) const
{
    SymbolInfo* symbol = scope->lookupLocal(name->ident);
    if (!symbol) {
        reportError("函数符号 " + name->ident + " 不存在");
        return nullptr;
    }
    std::vector<llvm::Type*> argTypes;
    for (const auto& type : symbol->paramTypes) {
        argTypes.push_back(typeInfoToLLVMType(type, ctx.context, true));
        if (!argTypes.back()) {
            reportError("函数 " + name->ident + " 的参数类型未知");
            return nullptr;
        }
    }
    // 隐式捕获参数：变量地址，以及变量位于堆对象中时所属的对象
    for (auto* captured : captures) {
        argTypes.insert(argTypes.end(), needsOwner(typeInfoFromSymbol(captured)) ? 2 : 1,
                        llvm::PointerType::get(ctx.context, 0));
    }
    // 重名由 LLVM 自动加后缀；加前缀避免覆盖 C 库中的同名函数
    const std::string llvmName = symbol->llvmName.empty() ? "vl." + name->ident : symbol->llvmName;
    const bool external = isExportC || !linkName.empty() || llvmName == "__vlang_user_main";
    llvm::Function* function = llvm::Function::Create(
        llvm::FunctionType::get(returnLLVMType(returnType, ctx), argTypes, false),
        external ? llvm::Function::ExternalLinkage : llvm::Function::InternalLinkage, llvmName, ctx.module);
    if (!sectionName.empty()) function->setSection(sectionName);
    // @target_feature：只有这个函数按这些扩展编译；调用处由语义分析要求 cpu.has 保护
    if (!targetFeatures.empty()) function->addFnAttr("target-features", llvmTargetFeatures(targetFeatures));
    symbol->llvmName = function->getName().str();
    symbol->value = function;
    return function;
}

llvm::Value* Func::codeGen(CodeGenContext& ctx) const
{
    // 顶层函数已统一声明；嵌套函数在定义处声明（defer 中的嵌套函数可能生成多次）
    SymbolInfo* symbol = scope->lookupLocal(name->ident);
    auto* function = symbol ? llvm::cast_or_null<llvm::Function>(symbol->value) : nullptr;
    if (!function || !function->empty()) function = declare(ctx);
    if (!function) return nullptr;

    std::vector<std::pair<llvm::Value*, llvm::Value*>> outer;
    for (auto* captured : captures) outer.emplace_back(captured->addr, captured->owner);

    emitFunctionBody(ctx, function, returnType, [&] {
        unsigned idx = 0;
        if (params) {
            for (const auto& param : params->params) {
                bindParameter(*function->getArg(idx++), body_scope->lookupLocal(param->ident), param->type, ctx);
            }
        }
        for (auto* captured : captures) {
            llvm::Argument* arg = function->getArg(idx++);
            arg->setName(captured->name + "_capture");
            captured->addr = arg;
            captured->owner = needsOwner(typeInfoFromSymbol(captured)) ? function->getArg(idx++) : nullptr;
        }
        stmts->codeGen(ctx);
        emitReturn(*this, return_value.get(), ctx);
    }, this, name->ident, isAsync);

    // 恢复捕获符号在外层函数中的地址
    for (size_t i = 0; i < captures.size(); ++i) {
        captures[i]->addr = outer[i].first;
        captures[i]->owner = outer[i].second;
    }
    if (!dispatchVariants.empty()) emitDispatch(function, ctx);
    return function;
}

// @dispatch：函数体移到 <名字>.base，再按每种扩展克隆一份（只改 target-features，后端按它选指令）；
// 原来的函数变成分派函数：第一次调用时按 cpu.has 的先后选定一份，之后直接跳转
void Func::emitDispatch(llvm::Function* function, CodeGenContext& ctx) const
{
    auto& b = ctx.builder;
    const std::string name = function->getName().str();
    llvm::Function* base = llvm::Function::Create(function->getFunctionType(), llvm::Function::InternalLinkage,
                                                  name + ".base", ctx.module);
    base->copyAttributesFrom(function);
    base->splice(base->begin(), function);
    for (unsigned i = 0; i < function->arg_size(); ++i) {
        base->getArg(i)->takeName(function->getArg(i));
        function->getArg(i)->replaceAllUsesWith(base->getArg(i));
    }
    if (llvm::DISubprogram* sp = function->getSubprogram()) {
        base->setSubprogram(sp);
        function->setSubprogram(nullptr);
    }
    std::vector<std::pair<const CpuFeature*, llvm::Function*>> variants;
    for (const auto& feature : dispatchVariants) {
        llvm::ValueToValueMapTy map;
        llvm::Function* copy = llvm::CloneFunction(base, map);
        copy->setName(name + "." + feature);
        copy->addFnAttr("target-features", llvmTargetFeatures({ feature }));
        variants.emplace_back(findCpuFeature(feature), copy);
    }

    auto* slot = new llvm::GlobalVariable(ctx.module, b.getPtrTy(), false, llvm::GlobalValue::InternalLinkage,
                                          llvm::ConstantPointerNull::get(b.getPtrTy()), name + ".chosen");
    const llvm::IRBuilderBase::InsertPointGuard keep(b);
    const llvm::DebugLoc noLoc;
    b.SetCurrentDebugLocation(noLoc);
    auto* entry = llvm::BasicBlock::Create(ctx.context, "entry", function);
    auto* choose = llvm::BasicBlock::Create(ctx.context, "choose", function);
    auto* call = llvm::BasicBlock::Create(ctx.context, "call", function);
    b.SetInsertPoint(entry);
    auto* chosen = b.CreateAlignedLoad(b.getPtrTy(), slot, llvm::Align(8), "chosen");
    chosen->setAtomic(llvm::AtomicOrdering::Monotonic);
    b.CreateCondBr(b.CreateIsNull(chosen), choose, call, llvm::MDBuilder(ctx.context).createBranchWeights(1, 1 << 10));

    b.SetInsertPoint(choose);
    llvm::FunctionCallee has = runtimeFn(ctx, "vlang_cpu_has", b.getInt32Ty(), { b.getInt32Ty() });
    llvm::Value* pick = base;
    for (auto it = variants.rbegin(); it != variants.rend(); ++it) {
        llvm::Value* yes = b.CreateIsNotNull(b.CreateCall(has, { b.getInt32(static_cast<uint32_t>(it->first->id)) }));
        pick = b.CreateSelect(yes, it->second, pick);
    }
    b.CreateAlignedStore(pick, slot, llvm::Align(8))->setAtomic(llvm::AtomicOrdering::Monotonic);
    b.CreateBr(call);

    b.SetInsertPoint(call);
    auto* target = b.CreatePHI(b.getPtrTy(), 2, "target");
    target->addIncoming(chosen, entry);
    target->addIncoming(pick, choose);
    std::vector<llvm::Value*> args;
    for (auto& arg : function->args()) args.push_back(&arg);
    auto* result = b.CreateCall(function->getFunctionType(), target, args);
    result->setTailCall();
    result->setAttributes(base->getAttributes());
    if (function->getReturnType()->isVoidTy()) b.CreateRetVoid();
    else b.CreateRet(result);
}

// ===== 表达式语句节点 =====
void ExprStmt::print(int indent) const
{
    if (expr) expr->print(indent);
}

llvm::Value* ExprStmt::codeGen(CodeGenContext& ctx) const
{
    if (expr) return expr->codeGen(ctx);
    return nullptr;
}

// ===== 函数调用表达式节点 =====
FuncCallExpr::FuncCallExpr(std::unique_ptr<IdentExpr> name, std::unique_ptr<ArgList> args)
    : name(std::move(name)), args(std::move(args)) {}

void FuncCallExpr::print(int indent) const 
{
    std::cout << std::string(indent, ' ') << "Call" << std::endl;
    name->print(indent + 2);
    if (args) {
        args->print(indent + 2);
    }
}

llvm::Value* FuncCallExpr::codeGen(CodeGenContext& ctx) const
{
    if (addrOf) return emitAddress(args->args[0].get(), ctx);
    SymbolInfo* function = identSymbol(name.get());
    if (!function) {
        reportError("函数: " + name->ident + " 未定义");
        return nullptr;
    }
    if (function->kind == SymbolKind::Enum) return emitEnumCast(*this, function, args.get(), ctx);
    if (function->kind == SymbolKind::Class && structTypeNames.count(function->className)) {
        return emitStructZeroInit(*this, function->className, ctx);
    }
    if (function->kind != SymbolKind::Function) return emitValueCall(*this, name.get(), args.get(), ctx);
    return emitCall(*this, function, args.get(), ctx);
}

// ===== 调用函数值 =====
ValueCallExpr::ValueCallExpr(std::unique_ptr<Expr> callee, std::unique_ptr<ArgList> args)
    : callee(std::move(callee)), args(std::move(args)) {}

void ValueCallExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "ValueCall" << std::endl;
    callee->print(indent + 2);
    if (args) args->print(indent + 2);
}

llvm::Value* ValueCallExpr::codeGen(CodeGenContext& ctx) const
{
    return emitValueCall(*this, callee.get(), args.get(), ctx);
}

// ===== 匿名函数 =====
LambdaExpr::LambdaExpr(std::unique_ptr<ParamList> params, std::unique_ptr<StmtList> body, TypeInfo returnType)
    : params(std::move(params)), body(std::move(body)), returnType(std::move(returnType)) {}

void LambdaExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Lambda" << std::endl;
    if (params) params->print(indent + 2);
    body->print(indent + 2);
}

llvm::Value* LambdaExpr::codeGen(CodeGenContext& ctx) const
{
    return emitClosure(*this, ctx);
}

// ===== 多个值 =====
TupleExpr::TupleExpr(std::vector<std::unique_ptr<Expr>> elements) : elements(std::move(elements)) {}

void TupleExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Tuple" << std::endl;
    for (const auto& element : elements) element->print(indent + 2);
}

llvm::Value* TupleExpr::codeGen(CodeGenContext& ctx) const
{
    // 全部求值之后再取得所有权：后面的元素可能从函数中途返回（try）
    std::vector<llvm::Value*> values;
    for (size_t i = 0; i < elements.size(); ++i) {
        const Expr* element = elements[i].get();
        llvm::Value* val = emitConvertedValue(*element, element, type.typeParams[i], ctx);
        if (!val) return nullptr;
        bool laterMayRun = false;
        for (size_t j = i + 1; j < elements.size(); ++j) laterMayRun = laterMayRun || mayRunCode(elements[j].get());
        values.push_back(stabilize(val, element, laterMayRun, ctx));
    }
    llvm::Value* result = llvm::UndefValue::get(typeInfoToLLVMValueType(type, ctx.context));
    std::vector<const SymbolInfo*> moved;
    for (size_t i = 0; i < elements.size(); ++i) {
        const TypeInfo& elemType = type.typeParams[i];
        // 返回局部变量时直接移出；同一变量出现多次时，其余位置需要副本
        auto* ident = dynamic_cast<const IdentExpr*>(elements[i].get());
        const SymbolInfo* symbol = ident ? identSymbol(ident) : nullptr;
        const bool movable = isReturn && symbol && std::find(moved.begin(), moved.end(), symbol) == moved.end();
        if (movable && moveLocal(ident, values[i], elemType, ctx)) moved.push_back(symbol);
        else values[i] = takeOwned(values[i], elemType, ctx);
        result = ctx.builder.CreateInsertValue(result, values[i], static_cast<unsigned>(i));
    }
    return trackOwned(result, type, ctx);
}

// ===== try =====
TryExpr::TryExpr(std::unique_ptr<Expr> call) : call(std::move(call)) {}

void TryExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Try" << std::endl;
    call->print(indent + 2);
}

llvm::Value* TryExpr::codeGen(CodeGenContext& ctx) const
{
    auto& b = ctx.builder;
    llvm::Value* val = call->codeGen(ctx);
    if (!val) return nullptr;
    const bool errorOnly = isErrorType(callType);
    const unsigned last = errorOnly ? 0 : static_cast<unsigned>(callType.typeParams.size() - 1);
    llvm::Value* err = errorOnly ? val : b.CreateExtractValue(val, last, "try.err");

    llvm::Function* fn = b.GetInsertBlock()->getParent();
    auto* failBB = llvm::BasicBlock::Create(ctx.context, "try.fail", fn);
    auto* okBB = llvm::BasicBlock::Create(ctx.context, "try.ok", fn);
    b.CreateCondBr(b.CreateIsNotNull(err), failBB, okBB);

    // 出错：其余返回值取默认值，连同 error 一起返回；临时值在两条路径上各自释放
    b.SetInsertPoint(failBB);
    const auto temps = ctx.ownedTemps;
    llvm::Value* slot = ctx.retAlloca;
    if (isTupleType(ctx.returnType)) {
        emitDefaultInit(slot, ctx.returnType, ctx);
        slot = b.CreateStructGEP(ctx.retAlloca->getAllocatedType(), slot,
                                 static_cast<unsigned>(ctx.returnType.typeParams.size() - 1));
    }
    // err 借用自调用结果，离开函数时结果会被释放：返回槽持有自己的引用
    b.CreateCall(runtimeFn(ctx, "vlang_retain", b.getVoidTy(), { b.getPtrTy() }), { err });
    b.CreateStore(err, slot);
    emitLeaveFunction(ctx, true);
    ctx.ownedTemps = temps;

    b.SetInsertPoint(okBB);
    if (errorOnly) return b.getInt32(0);
    val = takeOwned(val, callType, ctx);
    if (last == 1) return trackOwned(b.CreateExtractValue(val, 0), type, ctx);
    llvm::Value* rest = llvm::UndefValue::get(typeInfoToLLVMValueType(type, ctx.context));
    for (unsigned i = 0; i < last; ++i) rest = b.CreateInsertValue(rest, b.CreateExtractValue(val, i), i);
    return trackOwned(rest, type, ctx);
}
