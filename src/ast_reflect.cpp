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

// ===== 反射：辅助函数 - 生成 __vlang_string 常量值 =====
static llvm::Value* buildStringConstant(CodeGenContext& ctx, const std::string& str)
{
    return stringLiteral(str, ctx);
}

// ===== 反射：动态类型 =====
// 经由指针访问处于继承关系中的类时，以对象的实际类型为准，返回其反射信息；否则返回 nullptr
static llvm::Value* emitDynamicInfo(const Expr* target, llvm::Value* obj, CodeGenContext& ctx)
{
    const TypeInfo type = evaluateExprType(target);
    if (type.kind != SymbolKind::Class || type.pointerLevel != 1 || !isPolymorphic(type.className)) return nullptr;
    // 类型描述符的 reflect 字段；对象为 nil 时使用静态类型
    auto& b = ctx.builder;
    llvm::Value* staticType = getClassType(type.className, ctx);
    llvm::BasicBlock* entry = b.GetInsertBlock();
    auto* loadBB = llvm::BasicBlock::Create(ctx.context, "info.load", entry->getParent());
    auto* doneBB = llvm::BasicBlock::Create(ctx.context, "info.done", entry->getParent());
    b.CreateCondBr(b.CreateIsNull(obj), doneBB, loadBB);
    b.SetInsertPoint(loadBB);
    llvm::Value* dynamicType = emitObjectType(obj, ctx);
    b.CreateBr(doneBB);
    b.SetInsertPoint(doneBB);
    auto* typePtr = b.CreatePHI(b.getPtrTy(), 2, "obj.type");
    typePtr->addIncoming(staticType, entry);
    typePtr->addIncoming(dynamicType, loadBB);
    return b.CreateLoad(b.getPtrTy(), b.CreateConstGEP1_64(b.getInt8Ty(), typePtr, 56), "class.info");
}

static llvm::Value* loadInfo(llvm::Value* info, unsigned field, CodeGenContext& ctx)
{
    llvm::StructType* type = classInfoType(ctx);
    return ctx.builder.CreateLoad(type->getElementType(field), ctx.builder.CreateStructGEP(type, info, field));
}

// 名称表中的第 index 项，越界时为空串
static llvm::Value* emitNameLookup(llvm::Value* table, llvm::Value* count, llvm::Value* index, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    llvm::Type* strTy = b.getPtrTy();
    index = castValueToType(index, b.getInt64Ty(), ctx);
    llvm::Value* inRange = b.CreateICmpULT(index, b.CreateZExt(count, b.getInt64Ty()));
    llvm::AllocaInst* empty = createEntryAlloca(ctx, strTy, "reflect.empty");
    b.CreateStore(llvm::Constant::getNullValue(strTy), empty);
    return b.CreateLoad(strTy, b.CreateSelect(inRange, b.CreateGEP(strTy, table, { index }), empty), "reflect.name");
}

// 类自身的字段名（不含隐藏的虚表指针）
static std::vector<std::string> fieldNamesOf(const std::string& className)
{
    std::vector<std::string> names;
    for (const auto& [name, type] : classFieldLayouts[className]) {
        if (!name.starts_with("$")) names.push_back(name);
    }
    return names;
}

// fieldcount / methodcount 与 fieldname / methodname 的公共实现；countField 为反射信息中数量所在的字段
static llvm::Value* emitCount(const Expr* target, const std::vector<std::string>& names, unsigned countField, CodeGenContext& ctx)
{
    llvm::Value* val = target->codeGen(ctx);
    if (!val) return nullptr;
    if (llvm::Value* info = emitDynamicInfo(target, val, ctx)) return loadInfo(info, countField, ctx);
    return ctx.builder.getInt32(static_cast<uint32_t>(names.size()));
}

static llvm::Value* emitName(const ASTNode& node, const std::string& what, const Expr* target, const Expr* index,
                             const std::vector<std::string>& names, const std::string& tableName, unsigned countField,
                             CodeGenContext& ctx)
{
    const TypeInfo type = evaluateExprType(target);
    const bool isDynamic = type.pointerLevel == 1 && isPolymorphic(type.className);
    if (!isDynamic) {
        if (names.empty()) {
            node.reportError(what + ": 类 " + type.className + " 没有可用的名称");
            return buildStringConstant(ctx, "");
        }
        // 编译期常量快速路径
        if (auto* number = dynamic_cast<const NumberExpr*>(index)) {
            if (number->value < 0 || number->value >= static_cast<int64_t>(names.size())) {
                node.reportError(what + " 索引越界：" + std::to_string(number->value));
                return buildStringConstant(ctx, "");
            }
            target->codeGen(ctx);
            return buildStringConstant(ctx, names[static_cast<size_t>(number->value)]);
        }
    }
    llvm::Value* val = target->codeGen(ctx);
    if (!val) return nullptr;
    val = stabilize(val, target, mayRunCode(index), ctx);
    llvm::Value* idx = index->codeGen(ctx);
    if (!idx || !idx->getType()->isIntegerTy()) {
        node.reportError(what + " 的索引必须是整数");
        return buildStringConstant(ctx, "");
    }
    if (llvm::Value* info = emitDynamicInfo(target, val, ctx)) {
        return emitNameLookup(loadInfo(info, countField + 1, ctx), loadInfo(info, countField, ctx), idx, ctx);
    }
    return emitNameLookup(ctx.module.getNamedGlobal(tableName + type.className),
                          ctx.builder.getInt32(static_cast<uint32_t>(names.size())), idx, ctx);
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
    llvm::Value* val = target->codeGen(ctx);
    if (!val) return nullptr;
    if (llvm::Value* info = emitDynamicInfo(target.get(), val, ctx)) {
        return loadInfo(info, 0, ctx);
    }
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
    return emitCount(target.get(), fieldNamesOf(className), 1, ctx);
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
    return emitCount(target.get(), classMethodNames[className], 3, ctx);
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
    return emitName(*this, "fieldname", target.get(), index.get(), fieldNamesOf(className), "__vlang_reflect_fields_", 1, ctx);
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
    return emitName(*this, "methodname", target.get(), index.get(), classMethodNames[className], "__vlang_reflect_methods_", 3, ctx);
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

    // 3. 对象的实际类型可能是静态类型的任一子类，各自使用自己的方法表
    std::vector<std::string> classes{ className };
    const bool isDynamic = evaluateExprType(target.get()).pointerLevel == 1 && isPolymorphic(className);
    for (size_t i = 0; isDynamic && i < classes.size(); ++i) {
        const auto& children = classChildren[classes[i]];
        classes.insert(classes.end(), children.begin(), children.end());
    }

    auto* i32Ty = b.getInt32Ty();
    auto* ptrTy = llvm::PointerType::get(ctx.context, 0);
    llvm::AllocaInst* result = createEntryAlloca(ctx, i32Ty, "invoke_result");
    b.CreateStore(b.getInt32(0), result);
    llvm::Function* function = b.GetInsertBlock()->getParent();
    llvm::BasicBlock* endBB = llvm::BasicBlock::Create(ctx.context, "invoke_end", function);
    llvm::Value* vtable = isDynamic ? emitObjectType(thisPtr, ctx) : nullptr;
    bool found = false;
    for (const auto& candidate : classes) {
        // 4. 参数数量与类型均匹配的方法按名字分发
        auto* nextClassBB = llvm::BasicBlock::Create(ctx.context, "invoke_next_class", function);
        if (vtable) {
            auto* classBB = llvm::BasicBlock::Create(ctx.context, "invoke_class", function);
            b.CreateCondBr(b.CreateICmpEQ(vtable, getClassType(candidate, ctx)), classBB, nextClassBB);
            b.SetInsertPoint(classBB);
        }
        for (const auto& name : classMethodNames[candidate]) {
            const std::string& impl = classMethodImpls[candidate][name];
            const auto& types = memberParamTypes[impl];
            bool matches = types.size() == argCount;
            for (size_t i = 0; matches && i < argCount; ++i) {
                llvm::Type* expected = typeInfoToLLVMType(types[i], ctx.context, true);
                llvm::Type* actual = argValues[i]->getType();
                matches = expected == actual
                    || (!expected->isAggregateType() && !actual->isAggregateType()
                        && expected->isPointerTy() == actual->isPointerTy());
            }
            if (!matches) continue;
            found = true;
            llvm::Value* isMatch = b.CreateCall(runtimeFn(ctx, "vlang_string_eq", i32Ty, { ptrTy, ptrTy }),
                { nameVal, stringLiteral(name, ctx) });
            auto* callBB = llvm::BasicBlock::Create(ctx.context, "invoke_call_" + name, function);
            auto* nextBB = llvm::BasicBlock::Create(ctx.context, "invoke_next", function);
            b.CreateCondBr(b.CreateIsNotNull(isMatch), callBB, nextBB);

            b.SetInsertPoint(callBB);
            llvm::Function* callee = ctx.module.getFunction(impl);
            std::vector<llvm::Value*> callArgs{ thisPtr };
            for (size_t i = 0; i < argCount; ++i) {
                callArgs.push_back(castValueToType(argValues[i], callee->getArg(static_cast<unsigned>(i + 1))->getType(), ctx));
            }
            // 仅数值结果可以返回；其余结果在语句结束时释放
            llvm::Value* ret = finishCall(b.CreateCall(callee, callArgs), classMethodReturnTypes[candidate][name], ctx);
            if (ret->getType()->isIntegerTy() || ret->getType()->isFloatTy()) {
                b.CreateStore(castValueToType(ret, i32Ty, ctx), result);
            }
            b.CreateBr(endBB);
            b.SetInsertPoint(nextBB);
        }
        b.CreateBr(vtable ? endBB : nextClassBB);
        b.SetInsertPoint(nextClassBB);
    }
    b.CreateBr(endBB);
    b.SetInsertPoint(endBB);
    if (!found) {
        reportError("invoke: 未找到参数数量与类型匹配的方法（" + std::to_string(argCount) + " 个参数）");
        return nullptr;
    }
    return b.CreateLoad(i32Ty, result, "invoke_result_val");
}
