#include "ast.h"
#include "codegen_utils.h"
#include "errorReporter.h"
#include <llvm/IR/Type.h>
#include <map>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/MDBuilder.h>
#include <algorithm>

llvm::Value* emitSpanBulk(const MethodCallExpr& call, const TypeInfo& type, llvm::Value* sp, CodeGenContext& ctx);

// ===== Bool表达式节点 =====
// 比较运算构造函数
BoolExpr::BoolExpr(std::string symbol, std::unique_ptr<Expr> lhs, std::unique_ptr<Expr> rhs)
    : symbol(symbol)
    , lhs(std::move(lhs))
    , rhs(std::move(rhs)) {}

// 逻辑二元运算构造函数 (&&, ||)
BoolExpr::BoolExpr(std::string symbol, std::unique_ptr<BoolExpr> bool_lhs, std::unique_ptr<BoolExpr> bool_rhs)
    : symbol(symbol)
    , bool_lhs(std::move(bool_lhs))
    , bool_rhs(std::move(bool_rhs)) {}

// 逻辑一元运算构造函数 (!)
BoolExpr::BoolExpr(std::string symbol, std::unique_ptr<BoolExpr> operand)
    : symbol(symbol)
    , bool_lhs(std::move(operand)) {}

void BoolExpr::print(int indent) const 
{
    std::cout << std::string(indent, ' ') << "Bool(" << symbol << ")" << std::endl;
    if (lhs) lhs->print(indent + 2);
    if (rhs) rhs->print(indent + 2);
    if (bool_lhs) bool_lhs->print(indent + 2);
    if (bool_rhs) bool_rhs->print(indent + 2);
}

llvm::Value* BoolExpr::codeGen(CodeGenContext& ctx) const
{
    // ===== 逻辑非 (!) =====
    if (symbol == "!") {
        llvm::Value* operandVal = bool_lhs->codeGen(ctx);
        if (!operandVal) { reportError("! 操作数生成失败"); return nullptr; }
        return ctx.builder.CreateNot(operandVal, "lnot");
    }

    // ===== 逻辑与 (&&) — 短路求值 =====
    if (symbol == "&&") {
        llvm::Function* func = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* rhsBB = llvm::BasicBlock::Create(ctx.context, "and.rhs", func);
        llvm::BasicBlock* mergeBB = llvm::BasicBlock::Create(ctx.context, "and.merge", func);

        llvm::Value* lhsVal = bool_lhs->codeGen(ctx);
        if (!lhsVal) { reportError("&& 左操作数生成失败"); return nullptr; }
        llvm::BasicBlock* lhsBB = ctx.builder.GetInsertBlock();
        ctx.builder.CreateCondBr(lhsVal, rhsBB, mergeBB);

        ctx.builder.SetInsertPoint(rhsBB);
        llvm::Value* rhsVal = bool_rhs->codeGen(ctx);
        if (!rhsVal) { reportError("&& 右操作数生成失败"); return nullptr; }
        llvm::BasicBlock* rhsDoneBB = ctx.builder.GetInsertBlock();
        ctx.builder.CreateBr(mergeBB);

        ctx.builder.SetInsertPoint(mergeBB);
        llvm::PHINode* phi = ctx.builder.CreatePHI(llvm::Type::getInt1Ty(ctx.context), 2, "and.result");
        phi->addIncoming(llvm::ConstantInt::getFalse(ctx.context), lhsBB);
        phi->addIncoming(rhsVal, rhsDoneBB);
        return phi;
    }

    // ===== 逻辑或 (||) — 短路求值 =====
    if (symbol == "||") {
        llvm::Function* func = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* rhsBB = llvm::BasicBlock::Create(ctx.context, "or.rhs", func);
        llvm::BasicBlock* mergeBB = llvm::BasicBlock::Create(ctx.context, "or.merge", func);

        llvm::Value* lhsVal = bool_lhs->codeGen(ctx);
        if (!lhsVal) { reportError("|| 左操作数生成失败"); return nullptr; }
        llvm::BasicBlock* lhsBB = ctx.builder.GetInsertBlock();
        ctx.builder.CreateCondBr(lhsVal, mergeBB, rhsBB);

        ctx.builder.SetInsertPoint(rhsBB);
        llvm::Value* rhsVal = bool_rhs->codeGen(ctx);
        if (!rhsVal) { reportError("|| 右操作数生成失败"); return nullptr; }
        llvm::BasicBlock* rhsDoneBB = ctx.builder.GetInsertBlock();
        ctx.builder.CreateBr(mergeBB);

        ctx.builder.SetInsertPoint(mergeBB);
        llvm::PHINode* phi = ctx.builder.CreatePHI(llvm::Type::getInt1Ty(ctx.context), 2, "or.result");
        phi->addIncoming(llvm::ConstantInt::getTrue(ctx.context), lhsBB);
        phi->addIncoming(rhsVal, rhsDoneBB);
        return phi;
    }

    // ===== 比较运算 =====
    auto& b = ctx.builder;
    const TypeInfo lhsType = evaluateExprType(lhs.get());
    const TypeInfo rhsType = evaluateExprType(rhs.get());
    if (isFuncValueType(lhsType) && isFuncValueType(rhsType)) {
        reportError("函数值只能与 nil 比较");
        return nullptr;
    }
    const bool doubleCmp = !isStringType(lhsType) && !isStringType(rhsType)
        && (isDoubleType(lhsType) || isDoubleType(rhsType));
    llvm::Value* lhsVal = (doubleCmp && isPromotableToDouble(lhs.get()))
        ? emitExprAsDouble(lhs.get(), ctx) : lhs->codeGen(ctx);
    lhsVal = stabilize(lhsVal, lhs.get(), mayRunCode(rhs.get()), ctx);
    llvm::Value* rhsVal = (doubleCmp && isPromotableToDouble(rhs.get()))
        ? emitExprAsDouble(rhs.get(), ctx) : rhs->codeGen(ctx);
    if (!lhsVal || !rhsVal) {
        reportError("布尔表达式左右子表达式生成失败");
        return nullptr;
    }
    if (isSimdType(lhsType) || isSimdType(rhsType)) return emitSimdCompare(*this, symbol, lhsVal, rhsVal, lhsType, rhsType, ctx);

    llvm::Type* lhsTy = lhsVal->getType();
    llvm::Type* rhsTy = rhsVal->getType();
    const bool isEq = symbol == "==", isNe = symbol == "!=";

    // 字符串按内容比较
    const bool lhsString = isStringType(lhsType), rhsString = isStringType(rhsType);
    if (lhsString || rhsString) {
        if (lhsString != rhsString) {
            reportError("字符串只能与字符串比较");
            return nullptr;
        }
        auto* ptrTy = llvm::PointerType::get(ctx.context, 0);
        auto* i32Ty = b.getInt32Ty();
        llvm::Value* result = b.CreateCall(
            runtimeFn(ctx, isEq || isNe ? "vlang_string_eq" : "vlang_string_compare", i32Ty, { ptrTy, ptrTy }),
            { lhsVal, rhsVal }, "str.cmp");
        if (isEq) return b.CreateIsNotNull(result);
        if (isNe) return b.CreateIsNull(result);
        llvm::Value* zero = b.getInt32(0);
        if (symbol == "<")  return b.CreateICmpSLT(result, zero);
        if (symbol == "<=") return b.CreateICmpSLE(result, zero);
        if (symbol == ">")  return b.CreateICmpSGT(result, zero);
        return b.CreateICmpSGE(result, zero);
    }
    if (lhsTy->isAggregateType() || rhsTy->isAggregateType()) {
        reportError("类实例不支持比较");
        return nullptr;
    }

    if (lhsTy->isFloatingPointTy() || rhsTy->isFloatingPointTy()) {
        TypeInfo ftype{ SymbolKind::Float, {}, 0, true };
        ftype.floatBits = (lhsTy->isDoubleTy() || rhsTy->isDoubleTy()) ? 64 : 32;
        lhsVal = castTypedValue(lhsVal, lhsType, ftype, ctx);
        rhsVal = castTypedValue(rhsVal, rhsType, ftype, ctx);
        if (isEq) return b.CreateFCmpOEQ(lhsVal, rhsVal, "fcmp_eq");
        if (isNe) return b.CreateFCmpUNE(lhsVal, rhsVal, "fcmp_ne");
        if (symbol == "<")  return b.CreateFCmpOLT(lhsVal, rhsVal, "fcmp_lt");
        if (symbol == "<=") return b.CreateFCmpOLE(lhsVal, rhsVal, "fcmp_le");
        if (symbol == ">")  return b.CreateFCmpOGT(lhsVal, rhsVal, "fcmp_gt");
        if (symbol == ">=") return b.CreateFCmpOGE(lhsVal, rhsVal, "fcmp_ge");
        reportError("不支持的布尔操作符");
        return nullptr;
    }

    const bool usePointer = lhsTy->isPointerTy() || rhsTy->isPointerTy();
    if (usePointer && !isEq && !isNe) {
        reportError("指针仅支持==和!=比较");
        return nullptr;
    }
    bool isUnsignedCmp = false;
    if (usePointer) {
        llvm::Type* commonTy = llvm::PointerType::get(ctx.context, 0);
        lhsVal = castValueToType(lhsVal, commonTy, ctx);
        rhsVal = castValueToType(rhsVal, commonTy, ctx);
    } else {
        llvm::Type* commonTy = promotedIntType(lhsVal, rhsVal, ctx);
        TypeInfo dstInt{ SymbolKind::Int, {}, 0 };
        dstInt.intBits = static_cast<int>(commonTy->getIntegerBitWidth());
        bool lu = lhsType.isUnsigned && lhsType.intBits >= 32;
        bool ru = rhsType.isUnsigned && rhsType.intBits >= 32;
        isUnsignedCmp = (lu && ru) || (lu && lhsType.intBits >= rhsType.intBits) || (ru && rhsType.intBits >= lhsType.intBits);
        dstInt.isUnsigned = isUnsignedCmp;
        lhsVal = castTypedValue(lhsVal, lhsType, dstInt, ctx);
        rhsVal = castTypedValue(rhsVal, rhsType, dstInt, ctx);
    }
    if (isEq) return b.CreateICmpEQ(lhsVal, rhsVal, "cmpeq");
    if (isNe) return b.CreateICmpNE(lhsVal, rhsVal, "cmpne");
    if (isUnsignedCmp) {
        if (symbol == "<")  return b.CreateICmpULT(lhsVal, rhsVal, "cmpult");
        if (symbol == "<=") return b.CreateICmpULE(lhsVal, rhsVal, "cmpule");
        if (symbol == ">")  return b.CreateICmpUGT(lhsVal, rhsVal, "cmpugt");
        if (symbol == ">=") return b.CreateICmpUGE(lhsVal, rhsVal, "cmpuge");
    } else {
        if (symbol == "<")  return b.CreateICmpSLT(lhsVal, rhsVal, "cmplt");
        if (symbol == "<=") return b.CreateICmpSLE(lhsVal, rhsVal, "cmple");
        if (symbol == ">")  return b.CreateICmpSGT(lhsVal, rhsVal, "cmpgt");
        if (symbol == ">=") return b.CreateICmpSGE(lhsVal, rhsVal, "cmpge");
    }
    reportError("不支持的布尔操作符");
    return nullptr;
}

// ===== 整数常量节点 =====
NumberExpr::NumberExpr(int64_t val, int intBits) : value(val), intBits(intBits) {}

void NumberExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Number(" << value << ")" << std::endl;
}

llvm::Value* NumberExpr::codeGen(CodeGenContext& ctx) const
{
    if (intBits) return ctx.builder.getIntN(static_cast<unsigned>(intBits), static_cast<uint64_t>(value));
    // 超出 int 范围的字面量为 i64
    bool wide = value != static_cast<int32_t>(value);
    llvm::Type* ty = wide ? ctx.builder.getInt64Ty() : ctx.builder.getInt32Ty();
    return llvm::ConstantInt::get(ty, static_cast<uint64_t>(value), true);
}

// ===== 浮点常量节点 =====
FloatNumberExpr::FloatNumberExpr(double val) : value(val) {}

void FloatNumberExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Float(" << value << ")" << std::endl;
}

llvm::Value* FloatNumberExpr::codeGen(CodeGenContext& ctx) const
{
    return llvm::ConstantFP::get(llvm::Type::getFloatTy(ctx.context), value);
}

// ===== Nil =====
void NilExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Nil" << std::endl;
}

llvm::Value* NilExpr::codeGen(CodeGenContext& ctx) const
{
    auto* ptrTy = llvm::PointerType::getUnqual(ctx.context);
    return llvm::ConstantPointerNull::get(ptrTy);
}

// ===== 一元运算符节点 =====
UnaryExpr::UnaryExpr(char op, std::unique_ptr<Expr> rhs): op(op), rhs(std::move(rhs)) {}

void UnaryExpr::print(int indent) const  
{
    std::cout << std::string(indent, ' ') << "Unary(" << op << ")" << std::endl;
    rhs->print(indent+2);
}

ExprRef::ExprRef(const Expr* target) : target(target)
{
    lineno = target->lineno;
    column = target->column;
    endLine = target->endLine;
    endColumn = target->endColumn;
    fileId = target->fileId;
}

void ExprRef::print(int indent) const { target->print(indent); }

llvm::Value* ExprRef::codeGen(CodeGenContext& ctx) const { return target->codeGen(ctx); }

llvm::Value* UnaryExpr::codeGen(CodeGenContext& ctx) const
{
    if (overload) return overload->codeGen(ctx);
    llvm::Value* val = rhs->codeGen(ctx);
    if (!val) return nullptr;
    if (const TypeInfo t = evaluateExprType(rhs.get()); isSimdType(t)) return emitSimdUnary(*this, op, val, t, ctx);
    if (val->getType()->isAggregateType() || val->getType()->isPointerTy()) {
        reportError("一元运算仅支持数值类型");
        return nullptr;
    }
    const TypeInfo rhsType = evaluateExprType(rhs.get());
    if (val->getType()->isIntegerTy()) {
        llvm::Type* ty = promotedIntType(val, val, ctx);
        TypeInfo dst{ SymbolKind::Int, {}, 0 };
        dst.intBits = static_cast<int>(ty->getIntegerBitWidth());
        dst.isUnsigned = rhsType.isUnsigned && rhsType.intBits >= 32;
        val = castTypedValue(val, rhsType, dst, ctx);
    }
    if (op == '+') return val;
    if (op == '~') {
        if (val->getType()->isIntegerTy()) return ctx.builder.CreateNot(val, "not");
        reportError("浮点数不支持运算符 ~");
        return nullptr;
    }
    return val->getType()->isFloatingPointTy() ? ctx.builder.CreateFNeg(val) : ctx.builder.CreateNeg(val);
}

// ===== 取地址表达式节点 =====
AddressOfExpr::AddressOfExpr(std::unique_ptr<Expr> target)
    : target(std::move(target)) {}

void AddressOfExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "AddressOf" << std::endl;
    target->print(indent + 2);
}

llvm::Value* AddressOfExpr::codeGen(CodeGenContext& ctx) const
{
    if (auto ident = dynamic_cast<IdentExpr*>(target.get())) {
        // 数组的首元素地址与数组地址相同
        if (evaluateExprType(ident).kind == SymbolKind::Array) return ident->codeGen(ctx);
        return emitAddress(ident, ctx);
    }
    if (auto subscript = dynamic_cast<ArraySubscriptExpr*>(target.get())) {
        return subscript->getAddress(ctx);
    }
    reportError("无法对该表达式取地址");
    return nullptr;
}

// ===== 解引用表达式节点 =====
DereferenceExpr::DereferenceExpr(std::unique_ptr<Expr> pointerExpr)
    : pointerExpr(std::move(pointerExpr)) {}

void DereferenceExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Deref" << std::endl;
    pointerExpr->print(indent + 2);
}

llvm::Value* DereferenceExpr::getPointerValue(CodeGenContext& ctx) const
{
    llvm::Value* ptrVal = pointerExpr->codeGen(ctx);
    if (!ptrVal || !ptrVal->getType()->isPointerTy()) {
        reportError("尝试解引用非指针类型");
        return nullptr;
    }
    return ptrVal;
}

llvm::Value* DereferenceExpr::codeGen(CodeGenContext& ctx) const
{
    return loadValue(getPointerValue(ctx), evaluateExprType(this), ctx);
}

// ===== 二元运算符节点 =====
BinaryExpr::BinaryExpr(char op, std::unique_ptr<Expr> lhs, std::unique_ptr<Expr> rhs)
    : op(op), lhs(std::move(lhs)), rhs(std::move(rhs)) {}

void BinaryExpr::print(int indent) const 
{
    std::cout << std::string(indent, ' ') << "Binary(" << op << ")" << std::endl;
    lhs->print(indent + 2);
    rhs->print(indent + 2);
}

llvm::Value* BinaryExpr::codeGen(CodeGenContext& ctx) const
{
    if (overload) return overload->codeGen(ctx);
    const TypeInfo lhsType = evaluateExprType(lhs.get());
    const TypeInfo rhsType = evaluateExprType(rhs.get());
    const bool doubleOp = !isStringType(lhsType) && !isStringType(rhsType)
        && (isDoubleType(lhsType) || isDoubleType(rhsType));
    llvm::Value* lhsVal = (doubleOp && isPromotableToDouble(lhs.get()))
        ? emitExprAsDouble(lhs.get(), ctx) : lhs->codeGen(ctx);
    lhsVal = stabilize(lhsVal, lhs.get(), mayRunCode(rhs.get()), ctx);
    llvm::Value* rhsVal = (doubleOp && isPromotableToDouble(rhs.get()))
        ? emitExprAsDouble(rhs.get(), ctx) : rhs->codeGen(ctx);
    if (!lhsVal || !rhsVal) {
        reportError("二元运算的子表达式生成失败");
        return nullptr;
    }
    if (isFuncValueType(lhsType) || isFuncValueType(rhsType)) {
        reportError("函数值不支持算术运算");
        return nullptr;
    }
    return emitArithmetic(*this, op, lhsVal, rhsVal, lhsType, rhsType, ctx);
}

// ===== 数组下标访问运算节点 =====
ArraySubscriptExpr::ArraySubscriptExpr(std::unique_ptr<Expr> array, std::vector<std::unique_ptr<Expr>> subscript)
    : array(std::move(array)), subscript(std::move(subscript)) {}

void ArraySubscriptExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Array Subscript" << std::endl;
    array->print(indent + 2);
    for (const auto& index : subscript) index->print(indent + 4);
}

llvm::Value* ArraySubscriptExpr::codeGen(CodeGenContext& ctx) const
{
    if (overload) return overload->codeGen(ctx);
    const TypeInfo type = evaluateExprType(array.get());
    if (isSimdType(type)) return emitSimdLane(*this, array->codeGen(ctx), type, subscript[0].get(), ctx);
    if (!isStringType(type)) return loadValue(getAddress(ctx), evaluateExprType(this), ctx);

    // 字符串下标得到该位置的字节
    llvm::Value* str = stabilize(array->codeGen(ctx), array.get(), mayRunCode(subscript[0].get()), ctx);
    llvm::Value* index = str ? emitIndex(subscript[0].get(), type, ctx) : nullptr;
    if (!index) return nullptr;
    auto& b = ctx.builder;
    llvm::Value* byte = b.CreateCall(runtimeFn(ctx, "vlang_string_at", b.getInt32Ty(), { b.getPtrTy(), b.getInt64Ty() }),
                                     { str, index }, "str.byte");
    return b.CreateTrunc(byte, b.getInt8Ty());
}

llvm::Value* ArraySubscriptExpr::getAddress(CodeGenContext& ctx) const
{
    const TypeInfo type = evaluateExprType(array.get());
    auto& b = ctx.builder;

    // 被索引的是变量时先求值下标：下标表达式可能改变变量指向。否则按书写顺序求值
    llvm::Value* base = nullptr;
    const bool isFixedArray = type.kind == SymbolKind::Array;
    const bool baseFirst = !isFixedArray && mayRunCode(array.get());
    if (baseFirst) {
        const bool indexRuns = std::any_of(subscript.begin(), subscript.end(), [](const auto& e) { return mayRunCode(e.get()); });
        base = stabilize(array->codeGen(ctx), array.get(), indexRuns, ctx);
        if (!base) return nullptr;
    }
    std::vector<llvm::Value*> indices;
    for (const auto& expr : subscript) {
        indices.push_back(emitIndex(expr.get(), type, ctx));
        if (!indices.back()) return nullptr;
    }
    if (isFixedArray) {
        if (isLValue(array.get())) {
            base = emitAddress(array.get(), ctx);
        } else {
            llvm::Value* arrVal = array->codeGen(ctx);
            if (!arrVal) return nullptr;
            llvm::AllocaInst* tmp = createEntryAlloca(ctx, arrVal->getType(), "arr.rval");
            b.CreateStore(arrVal, tmp);
            base = tmp;
        }
    } else if (!baseFirst) {
        base = array->codeGen(ctx);
    }
    if (!base) return nullptr;

    if (isContainerType(type)) return emitElementPointer(base, type, indices[0], ctx);
    if (isSpanType(type)) {
        llvm::Value* dataPtr = b.CreateExtractValue(base, 0, "span.ptr");
        llvm::Value* spanLen = b.CreateExtractValue(base, 1, "span.len");
        llvm::Function* fn = b.GetInsertBlock()->getParent();
        llvm::Value* oob = b.CreateICmpUGE(indices[0], spanLen, "span.oob");
        auto* failBB = llvm::BasicBlock::Create(ctx.context, "span.oob.fail", fn);
        auto* okBB = llvm::BasicBlock::Create(ctx.context, "span.oob.ok", fn);
        b.CreateCondBr(oob, failBB, okBB, llvm::MDBuilder(ctx.context).createBranchWeights(1, 1 << 20));
        b.SetInsertPoint(failBB);
        std::string msg = sourceFileName(fileId) + ":" + std::to_string(lineno) + ":" + std::to_string(column) + ": span 下标越界";
        b.CreateCall(runtimeFn(ctx, "vlang_panic", b.getVoidTy(), { b.getPtrTy() }),
                     { b.CreateGlobalString(msg, ".span.oob") });
        b.CreateUnreachable();
        b.SetInsertPoint(okBB);
        llvm::Type* elemTy = typeInfoToLLVMValueType(spanElemType(type), ctx.context);
        return b.CreateGEP(elemTy, dataPtr, { indices[0] }, "span.elem");
    }
    // new T[n] 返回的堆指针
    if (type.kind == SymbolKind::Pointer && type.pointerLevel > 0) {
        llvm::Type* elemTy = typeInfoToLLVMValueType(subscriptElemType(type), ctx.context);
        return b.CreateGEP(elemTy, base, indices, "ptr.elem");
    }
    if (type.kind != SymbolKind::Array || indices.size() != type.dims.size()) {
        reportError("下标数量与数组维度不匹配");
        return nullptr;
    }
    // 运行期数组边界检查：无符号比较一次检查 < 0 与 >= dim
    llvm::Function* fn = b.GetInsertBlock()->getParent();
    for (size_t d = 0; d < type.dims.size(); ++d) {
        llvm::Value* oob = b.CreateICmpUGE(indices[d], b.getInt64(static_cast<uint64_t>(type.dims[d])), "arr.oob");
        auto* failBB = llvm::BasicBlock::Create(ctx.context, "arr.oob.fail", fn);
        auto* okBB = llvm::BasicBlock::Create(ctx.context, "arr.oob.ok", fn);
        b.CreateCondBr(oob, failBB, okBB, llvm::MDBuilder(ctx.context).createBranchWeights(1, 1 << 20));
        b.SetInsertPoint(failBB);
        std::string msg = sourceFileName(fileId) + ":" + std::to_string(lineno) + ":" + std::to_string(column) + ": 数组下标越界";
        b.CreateCall(runtimeFn(ctx, "vlang_panic", b.getVoidTy(), { b.getPtrTy() }),
                     { b.CreateGlobalString(msg, ".arr.oob") });
        b.CreateUnreachable();
        b.SetInsertPoint(okBB);
    }
    indices.insert(indices.begin(), b.getInt64(0));
    return b.CreateGEP(typeInfoToLLVMValueType(type, ctx.context), base, indices, "array_elem");
}

// ===== 成员访问表达式 =====
MemberAccessExpr::MemberAccessExpr(std::unique_ptr<Expr> target, std::unique_ptr<IdentExpr> member)
    : target(std::move(target))
    , member(std::move(member)) {}

void MemberAccessExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "MemberAccess" << std::endl;
    target->print(indent + 2);
    member->print(indent + 2);
}

llvm::Value* MemberAccessExpr::getPointer(CodeGenContext& ctx, llvm::Value** owner) const
{
    TypeInfo baseType = evaluateExprType(target.get());
    auto layoutIt = classFieldLayouts.find(baseType.className);
    llvm::StructType* structTy = layoutIt == classFieldLayouts.end() ? nullptr : classStructTypes[baseType.className];
    if (!structTy) {
        reportError("无法找到类布局：" + baseType.className);
        return nullptr;
    }
    const auto& layout = layoutIt->second;
    auto field = std::find_if(layout.begin(), layout.end(), [&](const auto& f) { return f.first == member->ident; });
    if (field == layout.end()) {
        reportError("成员不存在：" + member->ident);
        return nullptr;
    }

    llvm::Value* base = nullptr;
    if (baseType.pointerLevel == 0 && isLValue(target.get())) {
        base = emitAddress(target.get(), ctx, owner);
    } else {
        base = emitObjectPointer(target.get(), ctx);
        if (owner && baseType.pointerLevel > 0) *owner = base;
        if (base && baseType.pointerLevel > 0) emitNilCheck(base, *this, ctx);
    }
    if (!base) return nullptr;
    if (unionTypeNames.count(baseType.className)) return base;
    return ctx.builder.CreateStructGEP(structTy, base, static_cast<unsigned>(field - layout.begin()), member->ident + ".ptr");
}

static llvm::Value* emitConstSymbolValue(const SymbolInfo* symbol, CodeGenContext& ctx)
{
    if (symbol->kind == SymbolKind::Enum && taggedEnumLayouts.count(symbol->className)) {
        llvm::StructType* enumTy = getTaggedEnumStructType(symbol->className, ctx.context);
        llvm::Value* val = llvm::ConstantAggregateZero::get(enumTy);
        return ctx.builder.CreateInsertValue(val, ctx.builder.getInt32(static_cast<uint32_t>(symbol->constIntValue)), 0);
    }
    if (symbol->kind == SymbolKind::String) {
        return stringLiteral(symbol->constStrValue, ctx);
    }
    if (symbol->kind == SymbolKind::Float || symbol->isFloat) {
        llvm::Type* fty = symbol->floatBits == 64 ? llvm::Type::getDoubleTy(ctx.context) : llvm::Type::getFloatTy(ctx.context);
        return llvm::ConstantFP::get(fty, symbol->constFloatValue);
    }
    return llvm::ConstantInt::get(llvm::Type::getIntNTy(ctx.context, static_cast<unsigned>(symbol->intBits)),
                                  static_cast<uint64_t>(symbol->constIntValue), !symbol->isUnsigned);
}

llvm::Value* MemberAccessExpr::codeGen(CodeGenContext& ctx) const
{
    if (symbol) {
        // 模块中的枚举值、const 常量或函数
        if (symbol->isConst) return emitConstSymbolValue(symbol, ctx);
        return emitFunctionValue(*this, symbol, ctx);
    }
    llvm::Value* ptr = getPointer(ctx);
    if (!ptr) return nullptr;
    const TypeInfo type = evaluateExprType(this);
    return ctx.builder.CreateLoad(typeInfoToLLVMValueType(type, ctx.context), ptr, member->ident);
}

// ===== 方法调用 =====
MethodCallExpr::MethodCallExpr(std::unique_ptr<Expr> target, std::unique_ptr<IdentExpr> method, std::unique_ptr<ArgList> args)
    : target(std::move(target))
    , method(std::move(method))
    , args(std::move(args)) {}

void MethodCallExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "MethodCall" << std::endl;
    (fieldCallee ? fieldCallee : target)->print(indent + 2);
    method->print(indent + 2);
    if (args) args->print(indent + 2);
}

// 容器方法：参数形式为 (元素)、(下标)、(下标, 值) 或无参数
static llvm::Value* emitContainerMethod(const MethodCallExpr& call, const TypeInfo& type, CodeGenContext& ctx)
{
    ensureContainerRuntimeDeclared(ctx);
    auto& b = ctx.builder;
    const std::string& name = call.method->ident;
    const TypeInfo elem = containerElemType(type);
    const auto arg = [&](size_t i) { return call.args->args[i].get(); };
    const size_t argCount = call.args ? call.args->args.size() : 0;
    const std::string prefix = type.kind == SymbolKind::Vector ? "vlang_vector_" : type.kind == SymbolKind::Map ? "vlang_map_"
        : type.kind == SymbolKind::Deque ? "vlang_deque_" : type.kind == SymbolKind::Queue ? "vlang_queue_" : "vlang_channel_";
    llvm::Function* fn = ctx.module.getFunction(prefix + name);
    if (!fn) {
        call.reportError("未知的容器方法：" + name);
        return nullptr;
    }

    bool argsRun = false;
    for (size_t i = 0; i < argCount; ++i) argsRun = argsRun || mayRunCode(arg(i));
    llvm::Value* container = call.target->codeGen(ctx);
    if (!container) { call.reportError("容器变量无效"); return nullptr; }
    container = stabilize(container, call.target.get(), argsRun, ctx);

    // 求值元素并取得其所有权，交给容器
    auto ownedElement = [&](size_t i) -> llvm::Value* {
        llvm::Value* val = emitConvertedValue(call, arg(i), elem, ctx, true);
        // 元素是最后一个要求值的参数：移走变量之后不会再从中途返回
        return val ? (i + 1 == argCount ? takeOwnedFrom(arg(i), val, elem, ctx) : takeOwned(val, elem, ctx)) : nullptr;
    };
    auto spill = [&](llvm::Value* val) {
        llvm::AllocaInst* tmp = createEntryAlloca(ctx, val->getType(), "arg.tmp");
        b.CreateStore(val, tmp);
        return tmp;
    };

    if (name == "push" || name == "push_front" || name == "push_back" || name == "send") {
        llvm::Value* val = ownedElement(0);
        if (!val) return nullptr;
        b.CreateCall(fn, { container, spill(val) });
        return b.getInt32(0);
    }
    if (name == "pop" || name == "pop_front" || name == "pop_back" || name == "recv") {
        llvm::AllocaInst* out = createEntryAlloca(ctx, typeInfoToLLVMValueType(elem, ctx.context), "elem.out");
        b.CreateCall(fn, { container, out });
        // 取出的元素带一个引用
        return trackOwned(loadValue(out, elem, ctx), elem, ctx);
    }
    if (name == "front" || name == "back") return loadValue(b.CreateCall(fn, { container }), elem, ctx);
    if (name == "reserve") {
        llvm::Value* cap = castValueToType(arg(0)->codeGen(ctx), b.getInt64Ty(), ctx);
        b.CreateCall(fn, { container, cap });
        return b.getInt32(0);
    }
    if (name == "resize") {
        llvm::Value* count = castValueToType(arg(0)->codeGen(ctx), b.getInt64Ty(), ctx);
        llvm::Value* fillPtr = llvm::ConstantPointerNull::get(b.getPtrTy());
        if (argCount == 2) {
            llvm::Value* val = emitConvertedValue(call, arg(1), elem, ctx);
            if (!val) return nullptr;
            fillPtr = spill(val);
        }
        b.CreateCall(fn, { container, count, fillPtr });
        return b.getInt32(0);
    }
    if (name == "insert") {
        llvm::Value* index = castValueToType(arg(0)->codeGen(ctx), b.getInt64Ty(), ctx);
        llvm::Value* val = ownedElement(1);
        if (!val) return nullptr;
        b.CreateCall(fn, { container, index, spill(val) });
        return b.getInt32(0);
    }
    if (name == "keys") {
        llvm::Value* vec = b.CreateCall(fn, { container }, "map.keys");
        return trackOwned(vec, evaluateExprType(&call), ctx);
    }
    if (name == "span" && type.kind == SymbolKind::Vector) {
        llvm::Value* pos = b.getInt64(0);
        llvm::Value* count = nullptr;
        if (argCount == 0) {
            count = b.CreateCall(ctx.module.getFunction("vlang_vector_len"), { container }, "vec.len");
        } else {
            pos = castValueToType(arg(0)->codeGen(ctx), b.getInt64Ty(), ctx);
            count = castValueToType(arg(1)->codeGen(ctx), b.getInt64Ty(), ctx);
        }
        llvm::StructType* spanTy = vlangSpanType(ctx.context);
        llvm::AllocaInst* out = createEntryAlloca(ctx, spanTy, "vec.span");
        b.CreateCall(runtimeFn(ctx, "vlang_vector_span", b.getVoidTy(),
                               { b.getPtrTy(), b.getInt64Ty(), b.getInt64Ty(), b.getPtrTy() }),
                     { container, pos, count, out });
        return trackOwned(b.CreateLoad(spanTy, out, "span.val"), evaluateExprType(&call), ctx);
    }
    if (name == "get" || name == "set" || name == "contains" || name == "erase") {
        llvm::Value* index = emitIndex(arg(0), type, ctx);
        if (!index) return nullptr;
        if (name == "get") return loadValue(emitElementPointer(container, type, index, ctx), elem, ctx);
        if (name == "set") {
            if (type.kind == SymbolKind::Map) index = stabilize(index, arg(0), mayRunCode(arg(1)), ctx);
            llvm::Value* val = ownedElement(1);
            if (!val) return nullptr;
            emitElementStore(container, type, index, val, ctx);
            return b.getInt32(0);
        }
        if (name == "erase" && type.kind == SymbolKind::Vector) {
            b.CreateCall(fn, { container, index });
            return b.getInt32(0);
        }
        llvm::Value* result = b.CreateCall(fn, { container, spill(index) });
        return result->getType()->isVoidTy() ? b.getInt32(0) : castValueToType(result, b.getInt1Ty(), ctx);
    }
    // len / cap / empty / clear / close / closed
    llvm::Value* result = b.CreateCall(fn, { container });
    if (name == "closed" || name == "empty") return castValueToType(result, b.getInt1Ty(), ctx);
    return result->getType()->isVoidTy() ? b.getInt32(0) : castValueToType(result, b.getInt32Ty(), ctx);
}

// ===== 同步类型的方法 =====

// memory_order.X 字面量对应的 LLVM 内存序；省略时为 seq_cst（语义分析已检查只能写字面量）
static llvm::AtomicOrdering atomicOrder(const Expr* expr)
{
    const auto* member = dynamic_cast<const MemberAccessExpr*>(expr);
    const std::string name = member ? member->member->ident : "seq_cst";
    if (name == "relaxed") return llvm::AtomicOrdering::Monotonic;
    if (name == "acquire") return llvm::AtomicOrdering::Acquire;
    if (name == "release") return llvm::AtomicOrdering::Release;
    if (name == "acq_rel") return llvm::AtomicOrdering::AcquireRelease;
    return llvm::AtomicOrdering::SequentiallyConsistent;
}

static llvm::AtomicOrdering failureOrder(llvm::AtomicOrdering order)
{
    if (order == llvm::AtomicOrdering::AcquireRelease) return llvm::AtomicOrdering::Acquire;
    if (order == llvm::AtomicOrdering::Release) return llvm::AtomicOrdering::Monotonic;
    return order;
}

static llvm::Value* emitAtomicMethod(const MethodCallExpr& call, const TypeInfo& type, llvm::Value* obj, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    const std::string& name = call.method->ident;
    const TypeInfo valueType = type.typeParams[0];
    const bool isBool = valueType.intBits == 1;
    // bool 以 i8 存放：原子指令需要至少一个字节
    llvm::IntegerType* storeTy = b.getIntNTy(isBool ? 8 : std::max(8, valueType.intBits));
    const llvm::Align align(storeTy->getBitWidth() / 8);
    const size_t argCount = call.args ? call.args->args.size() : 0;
    const auto arg = [&](size_t i) { return call.args->args[i].get(); };
    const auto value = [&](size_t i) -> llvm::Value* {
        llvm::Value* v = convertValue(call, arg(i), arg(i)->codeGen(ctx), valueType, ctx);
        return v ? b.CreateZExtOrTrunc(v, storeTy) : nullptr;
    };
    const auto result = [&](llvm::Value* v) -> llvm::Value* {
        return isBool ? b.CreateICmpNE(v, llvm::ConstantInt::get(storeTy, 0)) : v;
    };
    const auto orderArg = [&](size_t valueArgs) {
        return atomicOrder(argCount > valueArgs ? arg(valueArgs) : nullptr);
    };

    if (name == "load") {
        auto* load = b.CreateLoad(storeTy, obj, "atomic.load");
        load->setAtomic(orderArg(0));
        load->setAlignment(align);
        return result(load);
    }
    if (name == "store") {
        llvm::Value* v = value(0);
        if (!v) return nullptr;
        auto* store = b.CreateStore(v, obj);
        store->setAtomic(orderArg(1));
        store->setAlignment(align);
        return b.getInt32(0);
    }
    if (name == "compare_exchange") {
        llvm::Value* expected = value(0);
        llvm::Value* desired = value(1);
        if (!expected || !desired) return nullptr;
        const llvm::AtomicOrdering order = orderArg(2);
        auto* cas = b.CreateAtomicCmpXchg(obj, expected, desired, align, order, failureOrder(order));
        return b.CreateExtractValue(cas, 1, "cas.ok");
    }
    static const std::map<std::string, llvm::AtomicRMWInst::BinOp> ops{
        { "exchange", llvm::AtomicRMWInst::Xchg }, { "fetch_add", llvm::AtomicRMWInst::Add },
        { "fetch_sub", llvm::AtomicRMWInst::Sub }, { "fetch_and", llvm::AtomicRMWInst::And },
        { "fetch_or", llvm::AtomicRMWInst::Or },   { "fetch_xor", llvm::AtomicRMWInst::Xor },
    };
    auto op = ops.find(name);
    if (op == ops.end()) {
        call.reportError("atomic 不存在方法：" + name);
        return nullptr;
    }
    llvm::Value* v = value(0);
    if (!v) return nullptr;
    return result(b.CreateAtomicRMW(op->second, obj, v, align, orderArg(1)));
}

static llvm::Value* emitSyncMethod(const MethodCallExpr& call, const TypeInfo& type, CodeGenContext& ctx)
{
    declareRuntime(ctx);
    auto& b = ctx.builder;
    const std::string& kind = type.className;
    const std::string& name = call.method->ident;
    const size_t argCount = call.args ? call.args->args.size() : 0;
    const auto arg = [&](size_t i) { return call.args->args[i].get(); };
    bool argsRun = false;
    for (size_t i = 0; i < argCount; ++i) argsRun = argsRun || mayRunCode(arg(i));
    llvm::Value* obj = call.target->codeGen(ctx);
    if (!obj) return nullptr;
    // 方法执行期间对象必须存活（例如 lock 阻塞时其他线程把字段改掉）
    obj = stabilize(obj, call.target.get(), true, ctx);
    const auto rt = [&](const std::string& fn, std::vector<llvm::Value*> args) {
        return b.CreateCall(ctx.module.getFunction(fn), args);
    };
    const auto asBool = [&](llvm::Value* v) { return b.CreateICmpNE(v, b.getInt32(0)); };
    const auto toI64 = [&](size_t i) { return castValueToType(arg(i)->codeGen(ctx), b.getInt64Ty(), ctx); };

    if (kind == "atomic") return emitAtomicMethod(call, type, obj, ctx);

    if (kind == "mutex" || kind == "rwlock") {
        const std::string prefix = "vlang_" + kind + "_";
        if (name == "get" || name == "set") {
            const TypeInfo valueType = type.typeParams[0];
            llvm::Value* slot = kind == "mutex" ? rt("vlang_mutex_value", { obj })
                                                : rt("vlang_rwlock_value", { obj, b.getInt32(name == "set") });
            if (name == "get") return loadValue(slot, valueType, ctx);
            llvm::Value* v = emitConvertedValue(call, arg(0), valueType, ctx);
            if (!v) return nullptr;
            v = takeOwnedFrom(arg(0), v, valueType, ctx);
            if (!v) return nullptr;
            emitReplace(slot, v, valueType, nullptr, ctx);
            return b.getInt32(0);
        }
        llvm::Value* r = rt(prefix + name, { obj });
        if (name.rfind("try_", 0) == 0) return asBool(r);
        return b.getInt32(0);
    }
    if (kind == "condvar") {
        if (name == "notify_one" || name == "notify_all") {
            rt("vlang_condvar_" + name, { obj });
            return b.getInt32(0);
        }
        llvm::Value* mutex = arg(0)->codeGen(ctx);
        if (!mutex) return nullptr;
        mutex = stabilize(mutex, arg(0), argCount > 1, ctx);
        if (name == "wait") {
            rt("vlang_condvar_wait", { obj, mutex });
            return b.getInt32(0);
        }
        return asBool(rt("vlang_condvar_wait_for", { obj, mutex, toI64(1) }));
    }
    if (kind == "once") {
        if (name == "done") return asBool(rt("vlang_once_done", { obj }));
        // once.call(f)：只有第一个调用者执行 f，其余调用者等它执行完
        llvm::Function* fn = ctx.currentFunction;
        auto* run = llvm::BasicBlock::Create(ctx.context, "once.run", fn);
        auto* after = llvm::BasicBlock::Create(ctx.context, "once.after", fn);
        b.CreateCondBr(asBool(rt("vlang_once_begin", { obj })), run, after);
        b.SetInsertPoint(run);
        if (!emitValueCall(call, arg(0), nullptr, ctx)) return nullptr;
        rt("vlang_once_end", { obj });
        b.CreateBr(after);
        b.SetInsertPoint(after);
        return b.getInt32(0);
    }
    if (kind == "job" && name == "run") {
        rt("vlang_job_run", { obj });
        return b.getInt32(0);
    }
    if (kind == "cancel_token") {
        if (name == "cancel") { rt("vlang_cancel_cancel", { obj }); return b.getInt32(0); }
        if (name == "cancelled") return asBool(rt("vlang_cancel_cancelled", { obj }));
        if (name == "cancel_after") { rt("vlang_cancel_after", { obj, toI64(0) }); return b.getInt32(0); }
        if (name == "done") return trackOwned(rt("vlang_cancel_done", { obj }), evaluateExprType(&call), ctx);
    }
    call.reportError(kind + " 不存在方法：" + name);
    return nullptr;
}

static llvm::Value* emitStringMethod(const MethodCallExpr& call, CodeGenContext& ctx)
{
    ensureStringRuntimeDeclared(ctx);
    const std::string& name = call.method->ident;
    const TypeInfo intType{ SymbolKind::Int, {}, 0 };
    const TypeInfo stringType{ SymbolKind::String, {}, 0 };
    std::vector<TypeInfo> params;
    if (name == "substr") params = { intType, intType };
    else if (name == "char_at") params = { intType };
    else if (name == "find" || name == "contains" || name == "split") params = { stringType };
    else if (name == "replace") params = { stringType, stringType };

    llvm::Value* self = call.target->codeGen(ctx);
    if (!self) { call.reportError("字符串变量无效"); return nullptr; }
    bool argsRun = call.args && std::any_of(call.args->args.begin(), call.args->args.end(),
                                            [](const auto& a) { return mayRunCode(a.get()); });
    self = stabilize(self, call.target.get(), argsRun, ctx);
    std::vector<llvm::Value*> values{ self };
    if (!emitArguments(call, call.args.get(), params, values, ctx, false)) return nullptr;

    if (name == "bytes") {
        auto& b = ctx.builder;
        llvm::StructType* spanTy = vlangSpanType(ctx.context);
        llvm::AllocaInst* out = createEntryAlloca(ctx, spanTy, "str.bytes");
        b.CreateCall(runtimeFn(ctx, "vlang_string_bytes", b.getVoidTy(), { b.getPtrTy(), b.getPtrTy() }),
                     { self, out });
        return trackOwned(b.CreateLoad(spanTy, out, "bytes.val"), evaluateExprType(&call), ctx);
    }
    if (name == "len") return stringLen(self, ctx);
    const TypeInfo resultType = evaluateExprType(&call);
    if (isStringType(resultType)) return callStringFn("vlang_string_" + name, values, ctx);
    auto& b = ctx.builder;
    llvm::Value* result = b.CreateCall(ctx.module.getFunction("vlang_string_" + name), values);
    if (name == "split") return trackOwned(result, resultType, ctx);
    return name == "contains" ? castValueToType(result, b.getInt1Ty(), ctx) : result;
}

// 是否有子类重写了 className 的方法
static bool isOverridden(const std::string& className, const std::string& method, const std::string& impl)
{
    auto it = classChildren.find(className);
    return it != classChildren.end() && std::any_of(it->second.begin(), it->second.end(), [&](const auto& child) {
        return classMethodImpls[child][method] != impl || isOverridden(child, method, impl);
    });
}

llvm::Value* MethodCallExpr::codeGen(CodeGenContext& ctx) const
{
    if (function) {
        if (function->kind == SymbolKind::Enum) return emitEnumCast(*this, function, args.get(), ctx);
        if (function->kind == SymbolKind::Class && structTypeNames.count(function->className)) {
            return emitStructZeroInit(*this, function->className, ctx);
        }
        return emitCall(*this, function, args.get(), ctx); // 模块中的函数（如 std.rand()）
    }
    if (fieldCallee) return emitValueCall(*this, fieldCallee.get(), args.get(), ctx);

    const TypeInfo type = evaluateExprType(target.get());
    if (isSimdType(type)) return emitSimdMethod(*this, type, ctx);
    if (type.kind == SymbolKind::Array) {
        auto& b = ctx.builder;
        if (method->ident == "len") {
            return b.getInt32(type.dims.empty() ? 0 : static_cast<uint32_t>(type.dims[0]));
        }
        if (method->ident == "span") {
            const uint64_t arrLen = type.dims.empty() ? 0 : static_cast<uint64_t>(type.dims[0]);
            const size_t argCount = args ? args->args.size() : 0;
            llvm::Value* pos = argCount == 2 ? castValueToType(args->args[0]->codeGen(ctx), b.getInt64Ty(), ctx) : b.getInt64(0);
            llvm::Value* count = argCount == 2 ? castValueToType(args->args[1]->codeGen(ctx), b.getInt64Ty(), ctx) : b.getInt64(arrLen);
            if (argCount == 2) {
                llvm::Function* fn = b.GetInsertBlock()->getParent();
                llvm::Value* badPos = b.CreateICmpUGT(pos, b.getInt64(arrLen));
                llvm::Value* rem = b.CreateSub(b.getInt64(arrLen), pos);
                llvm::Value* badCnt = b.CreateICmpUGT(count, rem);
                llvm::Value* bad = b.CreateOr(badPos, badCnt, "arr.span.oob");
                auto* failBB = llvm::BasicBlock::Create(ctx.context, "span.oob.fail", fn);
                auto* okBB = llvm::BasicBlock::Create(ctx.context, "span.oob.ok", fn);
                b.CreateCondBr(bad, failBB, okBB);
                b.SetInsertPoint(failBB);
                b.CreateCall(runtimeFn(ctx, "vlang_panic", b.getVoidTy(), { b.getPtrTy() }),
                             { b.CreateGlobalString("array span out of bounds", ".span.oob") });
                b.CreateUnreachable();
                b.SetInsertPoint(okBB);
            }
            llvm::Value* ownerObj = nullptr;
            llvm::Value* arrAddr = emitAddress(target.get(), ctx, &ownerObj);
            if (!arrAddr) return nullptr;
            if (ownerObj) {
                b.CreateCall(runtimeFn(ctx, "vlang_retain", b.getVoidTy(), { b.getPtrTy() }), { ownerObj });
            } else {
                ownerObj = llvm::ConstantPointerNull::get(b.getPtrTy());
            }
            llvm::Type* elemTy = typeInfoToLLVMValueType(arrayElemType(type), ctx.context);
            llvm::Value* dataPtr = b.CreateGEP(elemTy, arrAddr, { pos }, "arr.span.ptr");
            llvm::StructType* spanTy = vlangSpanType(ctx.context);
            llvm::Value* sp = llvm::UndefValue::get(spanTy);
            sp = b.CreateInsertValue(sp, dataPtr, 0);
            sp = b.CreateInsertValue(sp, count, 1);
            sp = b.CreateInsertValue(sp, ownerObj, 2);
            return trackOwned(sp, evaluateExprType(this), ctx);
        }
    }
    if (isSpanType(type)) {
        auto& b = ctx.builder;
        llvm::Value* sp = target->codeGen(ctx);
        if (!sp) return nullptr;
        llvm::Value* spLen = b.CreateExtractValue(sp, 1, "span.len");
        if (method->ident == "len") return b.CreateTrunc(spLen, b.getInt32Ty());
        if (method->ident == "empty") return b.CreateICmpEQ(spLen, b.getInt64(0));
        if (method->ident == "raw_ptr") return b.CreateExtractValue(sp, 0, "span.rawptr");
        if (method->ident == "fill" || method->ident == "copy_from" || method->ident.starts_with("read_")
            || method->ident.starts_with("write_")) {
            return emitSpanBulk(*this, type, sp, ctx);
        }
        if (method->ident == "span") {
            const size_t argCount = args ? args->args.size() : 0;
            llvm::Value* pos = argCount == 2 ? castValueToType(args->args[0]->codeGen(ctx), b.getInt64Ty(), ctx) : b.getInt64(0);
            llvm::Value* count = argCount == 2 ? castValueToType(args->args[1]->codeGen(ctx), b.getInt64Ty(), ctx) : spLen;
            if (argCount == 2) {
                llvm::Function* fn = b.GetInsertBlock()->getParent();
                llvm::Value* badPos = b.CreateICmpUGT(pos, spLen);
                llvm::Value* rem = b.CreateSub(spLen, pos);
                llvm::Value* badCnt = b.CreateICmpUGT(count, rem);
                llvm::Value* bad = b.CreateOr(badPos, badCnt, "subspan.oob");
                auto* failBB = llvm::BasicBlock::Create(ctx.context, "span.oob.fail", fn);
                auto* okBB = llvm::BasicBlock::Create(ctx.context, "span.oob.ok", fn);
                b.CreateCondBr(bad, failBB, okBB);
                b.SetInsertPoint(failBB);
                b.CreateCall(runtimeFn(ctx, "vlang_panic", b.getVoidTy(), { b.getPtrTy() }),
                             { b.CreateGlobalString("span subslice out of bounds", ".span.oob") });
                b.CreateUnreachable();
                b.SetInsertPoint(okBB);
            }
            llvm::Value* spPtr = b.CreateExtractValue(sp, 0, "span.ptr");
            llvm::Value* spOwner = b.CreateExtractValue(sp, 2, "span.owner");
            b.CreateCall(runtimeFn(ctx, "vlang_retain", b.getVoidTy(), { b.getPtrTy() }), { spOwner });
            llvm::Type* elemTy = typeInfoToLLVMValueType(spanElemType(type), ctx.context);
            llvm::Value* newPtr = b.CreateGEP(elemTy, spPtr, { pos }, "subspan.ptr");
            llvm::StructType* spanTy = vlangSpanType(ctx.context);
            llvm::Value* res = llvm::UndefValue::get(spanTy);
            res = b.CreateInsertValue(res, newPtr, 0);
            res = b.CreateInsertValue(res, count, 1);
            res = b.CreateInsertValue(res, spOwner, 2);
            return trackOwned(res, type, ctx);
        }
    }
    if (isRawPtrType(type)) {
        auto& b = ctx.builder;
        llvm::Value* p = target->codeGen(ctx);
        if (!p) return nullptr;
        const TypeInfo elem = rawPtrElemType(type);
        llvm::Type* elemTy = elem.isVoid ? static_cast<llvm::Type*>(b.getInt8Ty()) : typeInfoToLLVMValueType(elem, ctx.context);
        const std::string& m = method->ident;
        if (m == "addr") {
            return b.CreatePtrToInt(p, b.getInt64Ty(), "rawptr.addr");
        }
        if (m == "offset") {
            llvm::Value* n = castValueToType(args->args[0]->codeGen(ctx), b.getInt64Ty(), ctx);
            return b.CreateGEP(elemTy, p, { n }, "rawptr.off");
        }
        if (m == "add_bytes") {
            llvm::Value* n = castValueToType(args->args[0]->codeGen(ctx), b.getInt64Ty(), ctx);
            return b.CreateGEP(b.getInt8Ty(), p, { n }, "rawptr.bytes");
        }
        if (m == "read" || m == "volatile_read") {
            auto* ld = b.CreateLoad(elemTy, p, m == "volatile_read" ? "vload" : "rload");
            if (m == "volatile_read") ld->setVolatile(true);
            return ld;
        }
        if (m == "write" || m == "volatile_write") {
            llvm::Value* v = emitConvertedValue(*this, args->args[0].get(), elem, ctx);
            if (!v) return nullptr;
            auto* st = b.CreateStore(v, p);
            if (m == "volatile_write") st->setVolatile(true);
            return b.getInt32(0);
        }
        if (m == "as_span") {
            llvm::Value* len = castValueToType(args->args[0]->codeGen(ctx), b.getInt64Ty(), ctx);
            llvm::StructType* spanTy = vlangSpanType(ctx.context);
            llvm::Value* sp = llvm::UndefValue::get(spanTy);
            sp = b.CreateInsertValue(sp, p, 0);
            sp = b.CreateInsertValue(sp, len, 1);
            llvm::Value* owner = llvm::ConstantPointerNull::get(b.getPtrTy());
            if (args->args.size() == 2) {
                owner = args->args[1]->codeGen(ctx); // 借用：取走 span 的地方会保留 owner
                if (!owner) return nullptr;
            }
            sp = b.CreateInsertValue(sp, owner, 2);
            return sp;
        }
    }
    if (isSyncType(type)) return emitSyncMethod(*this, type, ctx);
    if (isContainerType(type)) return emitContainerMethod(*this, type, ctx);
    if (isStringType(type)) return emitStringMethod(*this, ctx);

    if (isWeakType(type)) {
        // weak.get()：目标仍存活时得到一个强引用，否则为 nil
        llvm::Value* cell = target->codeGen(ctx);
        if (!cell) return nullptr;
        llvm::Value* ref = ctx.builder.CreateCall(
            runtimeFn(ctx, "vlang_weak_load", ctx.builder.getPtrTy(), { ctx.builder.getPtrTy() }), { cell }, "weak.get");
        return trackOwned(ref, type.typeParams[0], ctx);
    }

    if (isInterfaceType(type)) {
        // 接口值：在对象类型描述符的接口表中找到该接口的方法表，按方法下标调用
        const auto& methods = interfaceMethods[type.className];
        const auto slot = static_cast<uint64_t>(
            std::find_if(methods.begin(), methods.end(), [&](const auto& m) { return m.name == method->ident; }) - methods.begin());
        if (slot >= methods.size()) return nullptr;
        llvm::Value* thisPtr = emitObjectPointer(target.get(), ctx);
        if (!thisPtr) return nullptr;
        emitNilCheck(thisPtr, *this, ctx);
        thisPtr = stabilize(thisPtr, target.get(), true, ctx);
        std::vector<llvm::Value*> callArgs{ thisPtr };
        if (!emitArguments(*this, args.get(), methods[slot].params, callArgs, ctx)) return nullptr;
        auto& b = ctx.builder;
        auto* ptrTy = b.getPtrTy();
        llvm::Value* table = b.CreateCall(
            runtimeFn(ctx, "vlang_interface_methods", ptrTy, { ptrTy, ptrTy }),
            { emitObjectType(thisPtr, ctx), interfaceId(type.className, ctx) }, "itable");
        llvm::Value* code = b.CreateLoad(ptrTy, b.CreateConstInBoundsGEP1_64(ptrTy, table, slot), "iface.method");
        std::vector<llvm::Type*> argTypes{ ptrTy };
        for (const auto& p : methods[slot].params) argTypes.push_back(typeInfoToLLVMType(p, ctx.context, true));
        auto* fnType = llvm::FunctionType::get(returnLLVMType(methods[slot].returnType, ctx), argTypes, false);
        return finishCall(b.CreateCall(fnType, code, callArgs), evaluateExprType(this), ctx);
    }

    const std::string& impl = classMethodImpls[type.className][method->ident];
    llvm::Function* callee = ctx.module.getFunction(impl);
    if (type.kind != SymbolKind::Class || !callee) {
        reportError("未找到方法定义：" + type.className + "." + method->ident);
        return nullptr;
    }
    llvm::Value* thisPtr = emitObjectPointer(target.get(), ctx);
    if (!thisPtr) return nullptr;
    if (type.pointerLevel > 0) {
        emitNilCheck(thisPtr, *this, ctx);
        thisPtr = stabilize(thisPtr, target.get(), true, ctx); // 方法执行期间 this 必须存活
    }
    std::vector<llvm::Value*> callArgs{ thisPtr };
    if (!emitArguments(*this, args.get(), memberParamTypes[impl], callArgs, ctx)) return nullptr;

    // 按值存放的实例类型是确定的；经由指针调用且存在重写时才需要查虚表
    llvm::Value* code = callee;
    if (type.pointerLevel > 0 && isOverridden(type.className, method->ident, impl)) {
        const auto& names = classMethodNames[type.className];
        const auto slot = static_cast<uint64_t>(std::find(names.begin(), names.end(), method->ident) - names.begin());
        auto* ptrTy = ctx.builder.getPtrTy();
        llvm::Value* vtable = emitVTable(thisPtr, type.className, false, ctx);
        code = ctx.builder.CreateLoad(ptrTy, ctx.builder.CreateConstInBoundsGEP1_64(ptrTy, vtable, slot), "virtual");
    }
    return finishCall(ctx.builder.CreateCall(callee->getFunctionType(), code, callArgs), evaluateExprType(this), ctx);
}

// ===== span 的批量操作与字节编解码 =====
static void spanPanicIf(llvm::Value* bad, const char* message, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    llvm::Function* fn = b.GetInsertBlock()->getParent();
    auto* failBB = llvm::BasicBlock::Create(ctx.context, "span.fail", fn);
    auto* okBB = llvm::BasicBlock::Create(ctx.context, "span.ok", fn);
    b.CreateCondBr(bad, failBB, okBB, llvm::MDBuilder(ctx.context).createBranchWeights(1, 1000));
    b.SetInsertPoint(failBB);
    b.CreateCall(runtimeFn(ctx, "vlang_panic", b.getVoidTy(), { b.getPtrTy() }), { b.CreateGlobalString(message, ".span.msg") });
    b.CreateUnreachable();
    b.SetInsertPoint(okBB);
}

llvm::Value* emitSpanBulk(const MethodCallExpr& call, const TypeInfo& type, llvm::Value* sp, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    const std::string& m = call.method->ident;
    const TypeInfo elem = spanElemType(type);
    llvm::Type* elemTy = typeInfoToLLVMValueType(elem, ctx.context);
    llvm::Value* ptr = b.CreateExtractValue(sp, 0, "span.ptr");
    llvm::Value* len = b.CreateExtractValue(sp, 1, "span.len");
    const auto& dl = ctx.module.getDataLayout();
    if (m == "copy_from") {
        // 源可以与目标重叠（memmove）；源比目标长时 panic，否则复制源的全部元素
        llvm::Value* src = call.args->args[0]->codeGen(ctx);
        if (!src) return nullptr;
        llvm::Value* srcLen = b.CreateExtractValue(src, 1, "src.len");
        spanPanicIf(b.CreateICmpUGT(srcLen, len), "span copy_from: source is longer than the destination", ctx);
        llvm::Value* bytes = b.CreateMul(srcLen, b.getInt64(dl.getTypeAllocSize(elemTy)), "copy.bytes");
        b.CreateMemMove(ptr, llvm::MaybeAlign(1), b.CreateExtractValue(src, 0, "src.ptr"), llvm::MaybeAlign(1), bytes);
        return b.getInt32(0);
    }
    if (m == "fill") {
        TypeInfo target = elem;
        target.isReadonly = false;
        llvm::Value* v = emitConvertedValue(call, call.args->args[0].get(), target, ctx);
        if (!v) return nullptr;
        if (dl.getTypeAllocSize(elemTy) == 1) {
            // bool is i1 in registers and one byte in memory: widen it (true is 1, never 0xff)
            b.CreateMemSet(ptr, b.CreateZExtOrBitCast(v, b.getInt8Ty()), len, llvm::MaybeAlign(1));
            return b.getInt32(0);
        }
        // 简单的计数循环，-O2 下会被向量化
        llvm::Function* fn = b.GetInsertBlock()->getParent();
        llvm::BasicBlock* entry = b.GetInsertBlock();
        auto* loopBB = llvm::BasicBlock::Create(ctx.context, "fill.loop", fn);
        auto* doneBB = llvm::BasicBlock::Create(ctx.context, "fill.done", fn);
        b.CreateCondBr(b.CreateICmpEQ(len, b.getInt64(0)), doneBB, loopBB);
        b.SetInsertPoint(loopBB);
        auto* i = b.CreatePHI(b.getInt64Ty(), 2, "fill.i");
        i->addIncoming(b.getInt64(0), entry);
        b.CreateStore(v, b.CreateInBoundsGEP(elemTy, ptr, { i }));
        llvm::Value* next = b.CreateAdd(i, b.getInt64(1), "fill.next", true, true);
        i->addIncoming(next, loopBB);
        b.CreateCondBr(b.CreateICmpEQ(next, len), doneBB, loopBB);
        b.SetInsertPoint(doneBB);
        return b.getInt32(0);
    }
    // read_u32(offset) / write_u32(offset, v)：小端，任意对齐
    const bool isWrite = m.starts_with("write_");
    const unsigned bits = static_cast<unsigned>(std::stoi(m.substr(isWrite ? 7 : 6)));
    llvm::Type* intTy = b.getIntNTy(bits);
    llvm::Value* off = castValueToType(call.args->args[0]->codeGen(ctx), b.getInt64Ty(), ctx);
    const uint64_t size = bits / 8;
    // off 当作无符号数：负数也会越界
    llvm::Value* bad = b.CreateOr(b.CreateICmpULT(len, b.getInt64(size)),
                                  b.CreateICmpUGT(off, b.CreateSub(len, b.getInt64(size))), "codec.oob");
    spanPanicIf(bad, isWrite ? "span write out of bounds" : "span read out of bounds", ctx);
    llvm::Value* at = b.CreateInBoundsGEP(b.getInt8Ty(), ptr, { off }, "codec.at");
    if (isWrite) {
        TypeInfo t{ SymbolKind::Int, {}, 0 };
        t.intBits = static_cast<int>(bits);
        t.isUnsigned = m[6] == 'u';
        llvm::Value* v = convertValue(call, call.args->args[1].get(), call.args->args[1]->codeGen(ctx), t, ctx);
        if (!v) return nullptr;
        v = castValueToType(v, intTy, ctx);
        if (dl.isBigEndian()) v = b.CreateUnaryIntrinsic(llvm::Intrinsic::bswap, v);
        b.CreateAlignedStore(v, at, llvm::MaybeAlign(1));
        return b.getInt32(0);
    }
    llvm::Value* v = b.CreateAlignedLoad(intTy, at, llvm::MaybeAlign(1), "codec.value");
    if (dl.isBigEndian()) v = b.CreateUnaryIntrinsic(llvm::Intrinsic::bswap, v);
    return v;
}

// ===== super 调用 =====
SuperCallExpr::SuperCallExpr(std::string method, std::unique_ptr<ArgList> args)
    : method(std::move(method)), args(std::move(args)), self(std::make_unique<IdentExpr>("this")) {}

void SuperCallExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Super(" << method << ")" << std::endl;
    if (args) args->print(indent + 2);
}

llvm::Value* SuperCallExpr::codeGen(CodeGenContext& ctx) const
{
    std::string impl;
    if (method.empty()) {
        const size_t argCount = args ? args->args.size() : 0;
        const std::string owner = ctorOwner(baseClass, argCount);
        if (owner.empty()) return ctx.builder.getInt32(0); // 父类没有定义构造函数
        impl = buildCtorName(owner, argCount);
    } else {
        impl = classMethodImpls[baseClass][method];
    }
    llvm::Function* callee = ctx.module.getFunction(impl);
    llvm::Value* thisPtr = self->codeGen(ctx);
    if (!callee || !thisPtr) {
        reportError("未找到父类的实现：" + impl);
        return nullptr;
    }
    std::vector<llvm::Value*> callArgs{ thisPtr };
    if (!emitArguments(*this, args.get(), memberParamTypes[impl], callArgs, ctx)) return nullptr;
    return finishCall(ctx.builder.CreateCall(callee, callArgs), returnType, ctx);
}

// ===== 结构体/联合体具名构造 =====
StructInitExpr::StructInitExpr(std::unique_ptr<Expr> target, std::string name,
                               std::vector<std::pair<std::string, std::unique_ptr<Expr>>> fields)
    : target(std::move(target)), name(std::move(name)), fields(std::move(fields)) {}

void StructInitExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "StructInit(" << resolvedType.className << ")" << std::endl;
    for (const auto& [fn, fe] : fields) {
        std::cout << std::string(indent + 2, ' ') << fn << ":" << std::endl;
        if (fe) fe->print(indent + 4);
    }
}

llvm::Value* StructInitExpr::codeGen(CodeGenContext& ctx) const
{
    if (asCall) return asCall->codeGen(ctx);
    // 后面的字段可能从中途返回（try）：那时已经写进这里的值不会被释放，所以只在其后不再运行代码时移走变量
    auto laterFieldsRun = [&](size_t i) {
        for (size_t j = i + 1; j < fields.size(); ++j) if (mayRunCode(fields[j].second.get())) return true;
        return false;
    };
    if (resolvedVariantTag >= 0 && isTaggedEnumType(resolvedType)) {
        const auto& info = taggedEnumLayouts[resolvedType.className];
        llvm::StructType* enumTy = getTaggedEnumStructType(resolvedType.className, ctx.context);
        const auto& variant = info.variants[static_cast<size_t>(resolvedVariantTag)];
        llvm::AllocaInst* slot = createEntryAlloca(ctx, enumTy, resolvedType.className + ".init");
        ctx.builder.CreateMemSet(slot, ctx.builder.getInt8(0),
                                 ctx.module.getDataLayout().getTypeAllocSize(enumTy), llvm::MaybeAlign());
        ctx.builder.CreateStore(ctx.builder.getInt32(variant.tag), ctx.builder.CreateStructGEP(enumTy, slot, 0, "tag.ptr"));
        llvm::Value* payloadPtr = ctx.builder.CreateStructGEP(enumTy, slot, 1, "payload.ptr");
        for (size_t fi = 0; fi < fields.size(); ++fi) {
            const auto& [fn, fexpr] = fields[fi];
            auto fit = std::find_if(variant.fields.begin(), variant.fields.end(), [&](const auto& f) { return f.first == fn; });
            if (fit == variant.fields.end()) { reportError("枚举变体不存在字段：" + fn); return nullptr; }
            llvm::Value* raw = emitConvertedValue(*fexpr, fexpr.get(), fit->second, ctx);
            if (!raw) return nullptr;
            llvm::Value* val = laterFieldsRun(fi) ? takeOwned(raw, fit->second, ctx) : takeOwnedFrom(fexpr.get(), raw, fit->second, ctx);
            if (!val) return nullptr;
            llvm::Value* fptr = ctx.builder.CreateStructGEP(variant.payloadStructTy, payloadPtr,
                                                            static_cast<unsigned>(fit - variant.fields.begin()), fn + ".ptr");
            ctx.builder.CreateStore(val, fptr);
        }
        return trackOwned(ctx.builder.CreateLoad(enumTy, slot, resolvedType.className + ".val"), resolvedType, ctx);
    }
    const std::string& sname = resolvedType.className;
    llvm::StructType* sty = classStructTypes[sname];
    auto layoutIt = classFieldLayouts.find(sname);
    if (!sty || layoutIt == classFieldLayouts.end()) {
        reportError("无法找到结构体布局：" + sname);
        return nullptr;
    }
    llvm::AllocaInst* slot = createEntryAlloca(ctx, sty, sname + ".init");
    if (auto ait = structAlignMap.find(sname); ait != structAlignMap.end() && ait->second > 0) {
        slot->setAlignment(llvm::Align(ait->second));
    }
    emitDefaultInit(slot, resolvedType, ctx, true);
    const bool isUnion = unionTypeNames.count(sname) > 0;
    const auto& layout = layoutIt->second;
    for (size_t fi = 0; fi < fields.size(); ++fi) {
        const auto& [fn, fexpr] = fields[fi];
        auto fit = std::find_if(layout.begin(), layout.end(), [&](const auto& f) { return f.first == fn; });
        if (fit == layout.end()) {
            reportError("结构体 " + sname + " 中不存在字段：" + fn);
            return nullptr;
        }
        llvm::Value* raw = emitConvertedValue(*fexpr, fexpr.get(), fit->second, ctx);
        if (!raw) return nullptr;
        llvm::Value* val = laterFieldsRun(fi) ? takeOwned(raw, fit->second, ctx) : takeOwnedFrom(fexpr.get(), raw, fit->second, ctx);
        if (!val) return nullptr;
        llvm::Value* fptr = isUnion
            ? static_cast<llvm::Value*>(slot)
            : ctx.builder.CreateStructGEP(sty, slot, static_cast<unsigned>(fit - layout.begin()), fn + ".ptr");
        if (isUnion) {
            ctx.builder.CreateStore(val, fptr);
        } else {
            emitReplace(fptr, val, fit->second, nullptr, ctx);
        }
    }
    return trackOwned(ctx.builder.CreateLoad(sty, slot, sname + ".val"), resolvedType, ctx);
}

// ===== 编译期布局查询 =====
LayoutQueryExpr::LayoutQueryExpr(Kind kind, TypeInfo queryType, std::string fieldName)
    : kind(kind), queryType(std::move(queryType)), fieldName(std::move(fieldName)) {}

void LayoutQueryExpr::print(int indent) const
{
    const char* tag = kind == Kind::SizeOf ? "SizeOf" : kind == Kind::AlignOf ? "AlignOf" : "OffsetOf";
    std::cout << std::string(indent, ' ') << tag << "(" << describeType(queryType);
    if (!fieldName.empty()) std::cout << ", " << fieldName;
    std::cout << ") = " << resolvedValue << std::endl;
}

llvm::Value* LayoutQueryExpr::codeGen(CodeGenContext& ctx) const
{
    return ctx.builder.getInt64(resolvedValue);
}

// ===== 显式标量类型转换 =====
CastExpr::CastExpr(TypeInfo targetType, std::unique_ptr<Expr> value)
    : targetType(std::move(targetType)), value(std::move(value)) {}

void CastExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Cast(" << describeType(targetType) << ")" << std::endl;
    if (value) value->print(indent + 2);
}

llvm::Value* CastExpr::codeGen(CodeGenContext& ctx) const
{
    if (!value) return nullptr;
    // f64(3.141592653589793) / f64(0.1 + 0.2) 直接以完整 double 精度生成
    if (isDoubleType(targetType) && isPromotableToDouble(value.get())) {
        return emitExprAsDouble(value.get(), ctx);
    }
    llvm::Value* src = value->codeGen(ctx);
    if (!src) return nullptr;
    const TypeInfo srcType = evaluateExprType(value.get());
    if (targetType.kind == SymbolKind::String && isSpanType(srcType)) {
        auto& b = ctx.builder;
        llvm::Value* dataPtr = b.CreateExtractValue(src, 0, "bytes.ptr");
        llvm::Value* len = b.CreateExtractValue(src, 1, "bytes.len");
        llvm::Value* str = b.CreateCall(runtimeFn(ctx, "vlang_string_new", b.getPtrTy(), { b.getPtrTy(), b.getInt64Ty() }),
                                        { dataPtr, len }, "str.from_bytes");
        return trackOwned(str, targetType, ctx);
    }
    return castTypedValue(src, srcType, targetType, ctx);
}

// ===== new 表达式 =====
NewExpr::NewExpr(std::unique_ptr<IdentExpr> className, std::unique_ptr<ArgList> args)
    : className(std::move(className))
    , args(std::move(args)) {}

void NewExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "NewExpr(" << className->ident << ")" << std::endl;
    if (args) args->print(indent + 2);
}

llvm::Value* NewExpr::codeGen(CodeGenContext& ctx) const
{
    llvm::StructType* classTy = classStructTypes[className->ident];
    if (!classTy) {
        reportError("无法找到类类型：" + className->ident);
        return nullptr;
    }

    // 对象由运行时清零，引用计数为 1，在本语句结束前作为临时值持有
    auto& b = ctx.builder;
    const TypeInfo type = evaluateExprType(this);
    llvm::Value* obj = trackOwned(emitNewObject(className->ident, ctx), type, ctx);
    emitInitHeapFields(obj, className->ident, ctx);

    size_t argCount = args ? args->args.size() : 0;
    std::string ctorName = buildCtorName(ctorOwner(className->ident, argCount), argCount);
    if (llvm::Function* ctor = ctx.module.getFunction(ctorName)) {
        std::vector<llvm::Value*> callArgs{ obj };
        if (!emitArguments(*this, args.get(), memberParamTypes[ctorName], callArgs, ctx)) return nullptr;
        b.CreateCall(ctor, callArgs);
    } else if (argCount > 0) {
        reportError("未找到匹配的构造函数：" + ctorName);
        return nullptr;
    }
    return obj;
}

// ===== new T[n] 数组堆分配表达式 =====
NewArrayExpr::NewArrayExpr(const std::string& elementTypeName, bool isFloat, std::unique_ptr<Expr> sizeExpr)
    : elementTypeName(elementTypeName), isFloat(isFloat), sizeExpr(std::move(sizeExpr)) {}

void NewArrayExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "NewArray(" << elementTypeName << ")" << std::endl;
    if (sizeExpr) sizeExpr->print(indent + 2);
}

llvm::Value* NewArrayExpr::codeGen(CodeGenContext& ctx) const
{
    (void)ctx; // 语法分析已报错：new T[n] 已移除
    return nullptr;
}

// ===== 标识符节点 =====
IdentExpr::IdentExpr(const std::string& ident, TypeInfo type) : ident(ident), type(type) {}

void IdentExpr::print(int indent) const 
{
    switch (type.kind) {
    case SymbolKind::Int:
    case SymbolKind::Float:
    case SymbolKind::Function:
    case SymbolKind::Program:
        std::cout << std::string(indent, ' ')
            << "Ident(" << ident << ": "
            << SymbolName[static_cast<int>(type.kind)] << ")" << std::endl;
        break;
    case SymbolKind::Pointer:
        std::cout << std::string(indent, ' ')
            << "Ident(" << ident << ": Pointer^" << std::max(1, type.pointerLevel) << ")" << std::endl;
        break;
    case SymbolKind::Array:
        std::cout << std::string(indent, ' ')
            << "Ident(" << ident << ": Array[";
        for (int i = 0; i < type.dims.size(); i++) {
            if (i != 0) std::cout << ",";
            std::cout << type.dims[i];
        }
        std::cout << "])" << std::endl;
        break;
    default:
        std::cout << std::string(indent, ' ') 
            << "Ident(" << ident << ")" << std::endl;
    }
}

llvm::Value* IdentExpr::codeGen(CodeGenContext& ctx) const
{
    SymbolInfo* info = identSymbol(this);
    if (!info) {
        reportError("标识符: " + ident + " 不存在");
        return nullptr;
    }
    if (info->isConst) return emitConstSymbolValue(info, ctx);
    if (info->kind == SymbolKind::Function) return emitFunctionValue(*this, info, ctx);
    if (info->kind == SymbolKind::Program || (info->kind == SymbolKind::Class && !info->addr)) {
        reportError("不能作为值使用的标识符: " + ident);
        return nullptr;
    }

    llvm::Value* addr = emitAddress(this, ctx);
    if (!addr) return nullptr;
    llvm::Value* val = loadValue(addr, typeInfoFromSymbol(info), ctx);
    if (!val) reportError("不支持的标识符类型: " + ident);
    return val;
}

// ===== C++ 风格容器构造表达式 =====
ContainerInitExpr::ContainerInitExpr(TypeInfo type, std::unique_ptr<ArgList> args)
    : type(std::move(type)), args(std::move(args)) {}

void ContainerInitExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "ContainerInit(" << describeType(type) << ")" << std::endl;
    if (args) args->print(indent + 2);
}

llvm::Value* ContainerInitExpr::codeGen(CodeGenContext& ctx) const
{
    ensureContainerRuntimeDeclared(ctx);
    auto& b = ctx.builder;
    const size_t argCount = args ? args->args.size() : 0;
    const TypeInfo elem = containerElemType(type);

    if (argCount == 0) {
        return trackOwned(createContainer(type, ctx), type, ctx);
    }

    if (type.kind == SymbolKind::Vector && argCount == 1 && isSpanType(evaluateExprType(args->args[0].get()))) {
        llvm::Value* sp = args->args[0]->codeGen(ctx);
        if (!sp) return nullptr;
        llvm::Value* ptr = b.CreateExtractValue(sp, 0, "span.ptr");
        llvm::Value* len = b.CreateExtractValue(sp, 1, "span.len");
        llvm::Value* vec = b.CreateCall(
            runtimeFn(ctx, "vlang_vector_from_span", b.getPtrTy(), { b.getPtrTy(), b.getPtrTy(), b.getInt64Ty() }),
            { elemDescriptor(elem, ctx), ptr, len }, "vec.from_span");
        return trackOwned(vec, type, ctx);
    }

    if (type.kind == SymbolKind::Vector || type.kind == SymbolKind::Deque) {
        const std::string prefix = type.kind == SymbolKind::Vector ? "vlang_vector_" : "vlang_deque_";
        llvm::Value* count = castValueToType(args->args[0]->codeGen(ctx), b.getInt64Ty(), ctx);
        if (!count) return nullptr;
        llvm::Value* elemType = elemDescriptor(elem, ctx);
        llvm::Value* container = nullptr;
        if (argCount == 1) {
            container = b.CreateCall(ctx.module.getFunction(prefix + "create_n"), { elemType, count }, "container.new");
        } else {
            llvm::Value* fillVal = emitConvertedValue(*this, args->args[1].get(), elem, ctx);
            if (!fillVal) return nullptr;
            llvm::AllocaInst* tmp = createEntryAlloca(ctx, fillVal->getType(), "fill.tmp");
            b.CreateStore(fillVal, tmp);
            container = b.CreateCall(ctx.module.getFunction(prefix + "create_fill"), { elemType, count, tmp }, "container.new");
        }
        return trackOwned(container, type, ctx);
    }

    if (type.kind == SymbolKind::Channel) {
        llvm::Value* cap = castValueToType(args->args[0]->codeGen(ctx), b.getInt64Ty(), ctx);
        if (!cap) return nullptr;
        llvm::Value* ch = b.CreateCall(ctx.module.getFunction("vlang_channel_create"),
                                       { elemDescriptor(elem, ctx), cap }, "channel.new");
        return trackOwned(ch, type, ctx);
    }

    return trackOwned(createContainer(type, ctx), type, ctx);
}
