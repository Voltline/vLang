#include "ast.h"
#include "codegen_utils.h"
#include "errorReporter.h"
#include <llvm/IR/Type.h>
#include <llvm/IR/DerivedTypes.h>

// ===== 反射：辅助函数 - 从表达式推导类名 =====
static std::string resolveClassNameFromExpr(const Expr* expr)
{
    TypeInfo ti = evaluateExprType(expr);
    // 允许类实例（pointerLevel==0）或类指针（pointerLevel>0）
    if (ti.kind == SymbolKind::Class && !ti.className.empty()) {
        return ti.className;
    }
    return "";
}

// ===== 反射：辅助函数 - 生成 __l25_string 常量值 =====
static llvm::Value* buildStringConstant(CodeGenContext& ctx, const std::string& str)
{
    llvm::StructType* strTy = getL25StringType(ctx.context);
    llvm::Constant* strConst = ctx.builder.CreateGlobalString(str, ".reflect_str");
    llvm::Value* result = llvm::UndefValue::get(strTy);
    llvm::Value* lenVal = llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx.context),
                                                  static_cast<int>(str.size()));
    result = ctx.builder.CreateInsertValue(result, lenVal, 0, "str_set_len");
    result = ctx.builder.CreateInsertValue(result, strConst, 1, "str_set_data");
    return result;
}

// ===== 反射：typename(expr) =====
TypenameExpr::TypenameExpr(std::unique_ptr<Expr> target) : target(std::move(target)) {}

void TypenameExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Typename" << std::endl;
    if (target) target->print(indent + 2);
}

llvm::Value* TypenameExpr::codeGen(CodeGenContext& ctx) const
{
    std::string className = resolveClassNameFromExpr(target.get());
    if (className.empty()) {
        // 非类类型，返回基础类型名称
        TypeInfo ti = evaluateExprType(target.get());
        if (ti.kind == SymbolKind::Int) className = "int";
        else if (ti.kind == SymbolKind::Float) className = "float";
        else if (ti.kind == SymbolKind::String) className = "string";
        else className = "unknown";
    }
    // 生成目标表达式（可能有副作用）
    target->codeGen(ctx);
    return buildStringConstant(ctx, className);
}

// ===== 反射：fieldcount(expr) =====
FieldCountExpr::FieldCountExpr(std::unique_ptr<Expr> target) : target(std::move(target)) {}

void FieldCountExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "FieldCount" << std::endl;
    if (target) target->print(indent + 2);
}

llvm::Value* FieldCountExpr::codeGen(CodeGenContext& ctx) const
{
    std::string className = resolveClassNameFromExpr(target.get());
    if (className.empty()) {
        reportError("fieldcount 仅支持类类型参数");
        return llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx.context), 0);
    }
    auto it = classFieldLayouts.find(className);
    int count = (it != classFieldLayouts.end()) ? static_cast<int>(it->second.size()) : 0;
    target->codeGen(ctx);
    return llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx.context), count);
}

// ===== 反射：methodcount(expr) =====
MethodCountExpr::MethodCountExpr(std::unique_ptr<Expr> target) : target(std::move(target)) {}

void MethodCountExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "MethodCount" << std::endl;
    if (target) target->print(indent + 2);
}

llvm::Value* MethodCountExpr::codeGen(CodeGenContext& ctx) const
{
    std::string className = resolveClassNameFromExpr(target.get());
    if (className.empty()) {
        reportError("methodcount 仅支持类类型参数");
        return llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx.context), 0);
    }
    auto it = classMethodNames.find(className);
    int count = (it != classMethodNames.end()) ? static_cast<int>(it->second.size()) : 0;
    target->codeGen(ctx);
    return llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx.context), count);
}

// ===== 反射：fieldname(expr, index) =====
FieldNameExpr::FieldNameExpr(std::unique_ptr<Expr> target, std::unique_ptr<Expr> index)
    : target(std::move(target)), index(std::move(index)) {}

void FieldNameExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "FieldName" << std::endl;
    if (target) target->print(indent + 2);
    if (index) index->print(indent + 2);
}

llvm::Value* FieldNameExpr::codeGen(CodeGenContext& ctx) const
{
    std::string className = resolveClassNameFromExpr(target.get());
    if (className.empty()) {
        reportError("fieldname 仅支持类类型参数");
        return buildStringConstant(ctx, "");
    }
    auto it = classFieldLayouts.find(className);
    if (it == classFieldLayouts.end() || it->second.empty()) {
        reportError("fieldname: 类 " + className + " 无字段");
        return buildStringConstant(ctx, "");
    }
    int fieldCount = static_cast<int>(it->second.size());

    // 编译期常量快速路径
    if (auto numExpr = dynamic_cast<const NumberExpr*>(index.get())) {
        int64_t idx = numExpr->value;
        if (idx < 0 || idx >= fieldCount) {
            reportError("fieldname 索引越界：" + std::to_string(idx));
            return buildStringConstant(ctx, "");
        }
        target->codeGen(ctx);
        return buildStringConstant(ctx, it->second[idx].first);
    }

    // 运行时索引：从全局查找表加载
    target->codeGen(ctx);
    llvm::Value* idxVal = index->codeGen(ctx);
    if (!idxVal) {
        reportError("fieldname 索引表达式生成失败");
        return buildStringConstant(ctx, "");
    }
    idxVal = castValueToType(idxVal, llvm::Type::getInt64Ty(ctx.context), ctx);

    llvm::StructType* strTy = getL25StringType(ctx.context);
    auto* arrTy = llvm::ArrayType::get(strTy, fieldCount);
    auto* gv = ctx.module.getNamedGlobal("__l25_reflect_fields_" + className);
    if (!gv) {
        reportError("fieldname: 反射查找表未生成");
        return buildStringConstant(ctx, "");
    }
    llvm::Value* zero = llvm::ConstantInt::get(llvm::Type::getInt64Ty(ctx.context), 0);
    llvm::Value* elemPtr = ctx.builder.CreateInBoundsGEP(arrTy, gv, { zero, idxVal }, "field_name_ptr");
    return ctx.builder.CreateLoad(strTy, elemPtr, "field_name_val");
}

// ===== 反射：methodname(expr, index) =====
MethodNameExpr::MethodNameExpr(std::unique_ptr<Expr> target, std::unique_ptr<Expr> index)
    : target(std::move(target)), index(std::move(index)) {}

void MethodNameExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "MethodName" << std::endl;
    if (target) target->print(indent + 2);
    if (index) index->print(indent + 2);
}

llvm::Value* MethodNameExpr::codeGen(CodeGenContext& ctx) const
{
    std::string className = resolveClassNameFromExpr(target.get());
    if (className.empty()) {
        reportError("methodname 仅支持类类型参数");
        return buildStringConstant(ctx, "");
    }
    auto it = classMethodNames.find(className);
    if (it == classMethodNames.end() || it->second.empty()) {
        reportError("methodname: 类 " + className + " 无方法");
        return buildStringConstant(ctx, "");
    }
    int methodCount = static_cast<int>(it->second.size());

    // 编译期常量快速路径
    if (auto numExpr = dynamic_cast<const NumberExpr*>(index.get())) {
        int64_t idx = numExpr->value;
        if (idx < 0 || idx >= methodCount) {
            reportError("methodname 索引越界：" + std::to_string(idx));
            return buildStringConstant(ctx, "");
        }
        target->codeGen(ctx);
        return buildStringConstant(ctx, it->second[idx]);
    }

    // 运行时索引：从全局查找表加载
    target->codeGen(ctx);
    llvm::Value* idxVal = index->codeGen(ctx);
    if (!idxVal) {
        reportError("methodname 索引表达式生成失败");
        return buildStringConstant(ctx, "");
    }
    idxVal = castValueToType(idxVal, llvm::Type::getInt64Ty(ctx.context), ctx);

    llvm::StructType* strTy = getL25StringType(ctx.context);
    auto* arrTy = llvm::ArrayType::get(strTy, methodCount);
    auto* gv = ctx.module.getNamedGlobal("__l25_reflect_methods_" + className);
    if (!gv) {
        reportError("methodname: 反射查找表未生成");
        return buildStringConstant(ctx, "");
    }
    llvm::Value* zero = llvm::ConstantInt::get(llvm::Type::getInt64Ty(ctx.context), 0);
    llvm::Value* elemPtr = ctx.builder.CreateInBoundsGEP(arrTy, gv, { zero, idxVal }, "method_name_ptr");
    return ctx.builder.CreateLoad(strTy, elemPtr, "method_name_val");
}

// ===== 反射：invoke(obj, name_expr [, args...]) =====
InvokeExpr::InvokeExpr(std::unique_ptr<Expr> target, std::unique_ptr<Expr> methodName, std::unique_ptr<ArgList> args)
    : target(std::move(target)), methodName(std::move(methodName)), args(std::move(args)) {}

void InvokeExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Invoke" << std::endl;
    if (target) target->print(indent + 2);
    if (methodName) methodName->print(indent + 2);
    if (args) args->print(indent + 2);
}

llvm::Value* InvokeExpr::codeGen(CodeGenContext& ctx) const
{
    // 1. 解析类名
    std::string className = resolveClassNameFromExpr(target.get());
    if (className.empty()) {
        reportError("invoke 仅支持类类型参数");
        return llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx.context), 0);
    }

    // 2. 依次求值对象、方法名与参数
    auto& b = ctx.builder;
    const size_t argCount = args ? args->args.size() : 0;
    auto laterRuns = [&](size_t from) {
        for (size_t i = from; i < argCount; ++i) {
            if (mayRunCode(args->args[i].get())) return true;
        }
        return false;
    };
    llvm::Value* thisPtr = emitObjectPointer(target.get(), ctx);
    if (!thisPtr) return nullptr;
    thisPtr = stabilize(thisPtr, target.get(), mayRunCode(methodName.get()) || laterRuns(0), ctx);
    llvm::Value* nameVal = methodName->codeGen(ctx);
    if (!nameVal || !isStringType(evaluateExprType(methodName.get()))) {
        reportError("invoke 方法名必须是字符串");
        return nullptr;
    }
    nameVal = stabilize(nameVal, methodName.get(), laterRuns(0), ctx);
    std::vector<llvm::Value*> argValues;
    for (size_t i = 0; i < argCount; ++i) {
        const Expr* arg = args->args[i].get();
        llvm::Value* val = arg->codeGen(ctx);
        if (!val) return nullptr;
        argValues.push_back(stabilize(val, arg, isStringType(evaluateExprType(arg)) || laterRuns(i + 1), ctx));
    }

    // 3. 参数数量与类型均匹配的方法
    std::vector<std::string> candidates;
    for (const auto& name : classMethodNames[className]) {
        const auto& types = memberParamTypes[className + "." + name];
        bool matches = types.size() == argCount;
        for (size_t i = 0; matches && i < argCount; ++i) {
            llvm::Type* expected = typeInfoToLLVMType(types[i], ctx.context, true);
            llvm::Type* actual = argValues[i]->getType();
            matches = expected == actual
                || (!expected->isAggregateType() && !actual->isAggregateType()
                    && expected->isPointerTy() == actual->isPointerTy());
        }
        if (matches) candidates.push_back(name);
    }
    if (candidates.empty()) {
        reportError("invoke: 未找到参数数量与类型匹配的方法（" + std::to_string(argCount) + " 个参数）");
        return nullptr;
    }

    // 4. 按名字分发
    auto* i32Ty = b.getInt32Ty();
    auto* ptrTy = llvm::PointerType::get(ctx.context, 0);
    llvm::AllocaInst* result = createEntryAlloca(ctx, i32Ty, "invoke_result");
    b.CreateStore(b.getInt32(0), result);
    llvm::Function* function = b.GetInsertBlock()->getParent();
    llvm::BasicBlock* endBB = llvm::BasicBlock::Create(ctx.context, "invoke_end", function);
    for (const auto& name : candidates) {
        llvm::Value* isMatch = b.CreateCall(runtimeFn(ctx, "l25_string_eq", i32Ty, { ptrTy, i32Ty, ptrTy, i32Ty }),
            { stringData(nameVal, ctx), stringLen(nameVal, ctx),
              b.CreateGlobalString(name, ".invoke_name"), b.getInt32(static_cast<uint32_t>(name.size())) });
        auto* callBB = llvm::BasicBlock::Create(ctx.context, "invoke_call_" + name, function);
        auto* nextBB = llvm::BasicBlock::Create(ctx.context, "invoke_next", function);
        b.CreateCondBr(b.CreateIsNotNull(isMatch), callBB, nextBB);

        b.SetInsertPoint(callBB);
        llvm::Function* callee = ctx.module.getFunction(className + "." + name);
        std::vector<llvm::Value*> callArgs{ thisPtr };
        for (size_t i = 0; i < argCount; ++i) {
            callArgs.push_back(castValueToType(argValues[i], callee->getArg(static_cast<unsigned>(i + 1))->getType(), ctx));
        }
        // 仅数值结果可以返回；其余结果在语句结束时释放
        llvm::Value* ret = finishCall(b.CreateCall(callee, callArgs), classMethodReturnTypes[className][name], ctx);
        if (ret->getType()->isIntegerTy() || ret->getType()->isFloatTy()) {
            b.CreateStore(castValueToType(ret, i32Ty, ctx), result);
        }
        b.CreateBr(endBB);
        b.SetInsertPoint(nextBB);
    }
    b.CreateBr(endBB);
    b.SetInsertPoint(endBB);
    return b.CreateLoad(i32Ty, result, "invoke_result_val");
}
