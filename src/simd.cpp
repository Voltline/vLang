/*
 * simd<T, N>：N 个 T 的定长向量，按值存放，编译为 LLVM 的 <N x T>。
 *
 *   let a = simd<f32, 4>(1.0, 2.0, 3.0, 4.0);
 *   let b = simd<f32, 4>.splat(0.5);
 *   let v = simd<f32, 4>.load(src, i);       // src: span<f32>、span<readonly f32> 或 vector<f32>
 *   let m = a < b;                           // simd<bool, 4>
 *   let c = m.select(a, b) * 2.0 + v;        // 标量自动铺满每个通道
 *   c.store(dst, i);
 *
 * 运算 + - * / % & | ^ << >> 和比较都按通道进行；比较得到 simd<bool, N>（掩码）。
 * 本文件是类型规则与代码生成；语义分析的入口在 semanticAnalysis.cpp。
 */
#include "ast.h"
#include "codegen_utils.h"
#include "errorReporter.h"
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/MDBuilder.h>

bool isSimdType(const TypeInfo& type)
{
    return type.kind == SymbolKind::Simd && type.pointerLevel == 0 && !type.typeParams.empty();
}

static TypeInfo plain(TypeInfo t)
{
    t.isConst = t.isReadonly = t.isInferred = false;
    return t;
}

TypeInfo simdElemType(const TypeInfo& type)
{
    if (type.typeParams.empty()) return TypeInfo{ SymbolKind::Int, {}, 0 };
    return plain(type.typeParams[0]);
}

TypeInfo makeSimdType(const TypeInfo& elem, int lanes)
{
    TypeInfo t{ SymbolKind::Simd, {}, 0 };
    t.typeParams.push_back(plain(elem));
    t.lanes = lanes;
    return t;
}

TypeInfo simdMaskType(int lanes)
{
    TypeInfo b{ SymbolKind::Int, {}, 0 };
    b.intBits = 1;
    b.isUnsigned = true;
    return makeSimdType(b, lanes);
}

static bool isFloatElem(const TypeInfo& e) { return e.kind == SymbolKind::Float || e.isFloat; }
static bool isBoolElem(const TypeInfo& e) { return !isFloatElem(e) && e.kind == SymbolKind::Int && e.intBits == 1; }
static bool isScalar(const TypeInfo& t)
{
    return t.pointerLevel == 0 && t.dims.empty() && (t.kind == SymbolKind::Int || t.kind == SymbolKind::Float || t.isFloat);
}

std::string simdTypeProblem(const TypeInfo& type)
{
    if (type.typeParams.empty()) return "simd 需要元素类型和通道数，例如 simd<f32, 4>";
    const TypeInfo& e = type.typeParams[0];
    if (!isScalar(e)) return "simd 的元素只能是整数、浮点数或 bool，不能是 " + describeType(e);
    const int n = type.lanes;
    if (n < 2 || n > 64 || (n & (n - 1)) != 0) {
        return "simd 的通道数只能是 2、4、8、16、32 或 64，实际为 " + std::to_string(n);
    }
    return "";
}

TypeInfo simdResultType(const TypeInfo& lhs, const TypeInfo& rhs)
{
    return plain(isSimdType(lhs) ? lhs : rhs);
}

static bool sameSimd(const TypeInfo& a, const TypeInfo& b)
{
    return describeType(plain(a)) == describeType(plain(b));
}

// 一侧是 simd、另一侧是同一个 simd 或可以铺满的标量时返回 ""，否则返回错误
std::string simdOperandProblem(const std::string& op, const TypeInfo& lhs, const TypeInfo& rhs)
{
    const TypeInfo& v = isSimdType(lhs) ? lhs : rhs;
    const TypeInfo& other = isSimdType(lhs) ? rhs : lhs;
    const TypeInfo e = simdElemType(v);
    const bool shift = op == "<<" || op == ">>";
    const bool compare = op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=";
    if (shift && !isSimdType(lhs)) return "移位的左侧必须是 simd，右侧可以是 simd 或整数";
    if (isSimdType(other)) {
        if (!shift && !sameSimd(lhs, rhs)) {
            return "两侧的 simd 类型不同：" + describeType(lhs) + " 和 " + describeType(rhs)
                   + "；可以用 " + describeType(v) + ".from(x) 转换";
        }
        if (shift && (other.lanes != v.lanes || isFloatElem(simdElemType(other)) || isBoolElem(simdElemType(other)))) {
            return "移位量需要是同样通道数的整数 simd 或一个整数，实际为 " + describeType(other);
        }
    } else if (!isScalar(other)) {
        return describeType(v) + " 不能和 " + describeType(other) + " 运算";
    } else if (isBoolElem(e) != (other.kind == SymbolKind::Int && other.intBits == 1 && !isFloatElem(other))) {
        return describeType(v) + " 不能和 " + describeType(other) + " 运算";
    } else if (!isFloatElem(e) && isFloatElem(other)) {
        return "整数的 " + describeType(v) + " 不能和浮点数运算；可以用 simd<f32, " + std::to_string(v.lanes) + ">.from(x) 转换";
    }
    if (compare) {
        if (isBoolElem(e) && op != "==" && op != "!=") return "simd<bool, N> 只能用 == 和 != 比较";
        return "";
    }
    if (isBoolElem(e)) {
        if (op != "&" && op != "|" && op != "^") return "掩码 simd<bool, N> 只支持 &、| 和 ^，实际为 " + op;
        return "";
    }
    if (isFloatElem(e) && op != "+" && op != "-" && op != "*" && op != "/") {
        return "浮点 " + describeType(v) + " 不支持运算符 " + op;
    }
    return "";
}

// ===== 代码生成 =====

static llvm::Value* lanesOf(llvm::Value* v, const TypeInfo& from, const TypeInfo& simd, CodeGenContext& ctx)
{
    if (!v) return nullptr;
    if (isSimdType(from)) return v;
    llvm::Value* s = castTypedValue(v, from, simdElemType(simd), ctx);
    return ctx.builder.CreateVectorSplat(static_cast<unsigned>(simd.lanes), s, "splat");
}

static std::string where(const ASTNode& node)
{
    return sourceFileName(node.fileId) + ":" + std::to_string(node.lineno) + ":" + std::to_string(node.column) + ": ";
}

// bad 为真时 panic
static void panicIf(const ASTNode& node, llvm::Value* bad, const std::string& what, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    llvm::Function* fn = b.GetInsertBlock()->getParent();
    auto* failBB = llvm::BasicBlock::Create(ctx.context, "simd.fail", fn);
    auto* okBB = llvm::BasicBlock::Create(ctx.context, "simd.ok", fn);
    b.CreateCondBr(bad, failBB, okBB, llvm::MDBuilder(ctx.context).createBranchWeights(1, 1 << 20));
    b.SetInsertPoint(failBB);
    b.CreateCall(runtimeFn(ctx, "vlang_panic", b.getVoidTy(), { b.getPtrTy() }),
                 { b.CreateGlobalString(where(node) + what, ".simd.panic") });
    b.CreateUnreachable();
    b.SetInsertPoint(okBB);
}

llvm::Value* emitSimdBinary(const ASTNode& node, char op, llvm::Value* lhs, llvm::Value* rhs,
                            const TypeInfo& lhsType, const TypeInfo& rhsType, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    const TypeInfo v = simdResultType(lhsType, rhsType);
    const TypeInfo e = simdElemType(v);
    const bool shift = op == 'l' || op == 'r';
    lhs = lanesOf(lhs, lhsType, v, ctx);
    if (shift && !isSimdType(rhsType)) {
        rhs = b.CreateVectorSplat(static_cast<unsigned>(v.lanes), castTypedValue(rhs, rhsType, e, ctx), "splat");
    } else if (shift) {
        rhs = castTypedValue(rhs, rhsType, makeSimdType(e, v.lanes), ctx);
        if (rhs && rhs->getType() != lhs->getType()) {
            rhs = b.CreateIntCast(rhs, lhs->getType(), !simdElemType(rhsType).isUnsigned, "shift.amt");
        }
    } else {
        rhs = lanesOf(rhs, rhsType, v, ctx);
    }
    if (!lhs || !rhs) return nullptr;
    if (isFloatElem(e)) {
        switch (op) {
        case '+': return b.CreateFAdd(lhs, rhs, "vfadd");
        case '-': return b.CreateFSub(lhs, rhs, "vfsub");
        case '*': return b.CreateFMul(lhs, rhs, "vfmul");
        case '/': return b.CreateFDiv(lhs, rhs, "vfdiv");
        }
        node.reportError("浮点 simd 不支持这个运算符");
        return nullptr;
    }
    auto* vecTy = llvm::cast<llvm::FixedVectorType>(lhs->getType());
    const unsigned bits = vecTy->getElementType()->getIntegerBitWidth();
    const bool isUnsigned = e.isUnsigned;
    if (shift) {
        // 移位量按位宽取模，与标量相同
        rhs = b.CreateAnd(rhs, llvm::ConstantInt::get(vecTy, bits - 1));
        if (op == 'l') return b.CreateShl(lhs, rhs, "vshl");
        return isUnsigned ? b.CreateLShr(lhs, rhs, "vlshr") : b.CreateAShr(lhs, rhs, "vashr");
    }
    switch (op) {
    case '&': return b.CreateAnd(lhs, rhs, "vand");
    case '|': return b.CreateOr(lhs, rhs, "vor");
    case '^': return b.CreateXor(lhs, rhs, "vxor");
    case '+': return b.CreateAdd(lhs, rhs, "vadd");
    case '-': return b.CreateSub(lhs, rhs, "vsub");
    case '*': return b.CreateMul(lhs, rhs, "vmul");
    case '/':
    case '%': {
        llvm::Value* zero = b.CreateOrReduce(b.CreateICmpEQ(rhs, llvm::Constant::getNullValue(vecTy)));
        panicIf(node, zero, "整数除以零", ctx);
        if (!isUnsigned) {
            // MIN / -1 溢出：按标量的回绕结果算（商为 MIN，余数为 0）
            llvm::Value* min = llvm::ConstantInt::get(vecTy, llvm::APInt::getSignedMinValue(bits));
            llvm::Value* minus1 = llvm::ConstantInt::getSigned(vecTy, -1);
            llvm::Value* overflow = b.CreateAnd(b.CreateICmpEQ(lhs, min), b.CreateICmpEQ(rhs, minus1));
            rhs = b.CreateSelect(overflow, llvm::ConstantInt::get(vecTy, 1), rhs);
        }
        if (op == '/') return isUnsigned ? b.CreateUDiv(lhs, rhs, "vudiv") : b.CreateSDiv(lhs, rhs, "vsdiv");
        return isUnsigned ? b.CreateURem(lhs, rhs, "vurem") : b.CreateSRem(lhs, rhs, "vsrem");
    }
    }
    node.reportError("simd 不支持这个运算符");
    return nullptr;
}

llvm::Value* emitSimdCompare(const ASTNode& node, const std::string& op, llvm::Value* lhs, llvm::Value* rhs,
                             const TypeInfo& lhsType, const TypeInfo& rhsType, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    const TypeInfo v = simdResultType(lhsType, rhsType);
    const TypeInfo e = simdElemType(v);
    lhs = lanesOf(lhs, lhsType, v, ctx);
    rhs = lanesOf(rhs, rhsType, v, ctx);
    if (!lhs || !rhs) return nullptr;
    using P = llvm::CmpInst::Predicate;
    if (isFloatElem(e)) {
        P p = op == "==" ? P::FCMP_OEQ : op == "!=" ? P::FCMP_UNE : op == "<" ? P::FCMP_OLT
            : op == "<=" ? P::FCMP_OLE : op == ">" ? P::FCMP_OGT : P::FCMP_OGE;
        return b.CreateFCmp(p, lhs, rhs, "vfcmp");
    }
    const bool u = e.isUnsigned;
    P p = op == "==" ? P::ICMP_EQ : op == "!=" ? P::ICMP_NE
        : op == "<" ? (u ? P::ICMP_ULT : P::ICMP_SLT) : op == "<=" ? (u ? P::ICMP_ULE : P::ICMP_SLE)
        : op == ">" ? (u ? P::ICMP_UGT : P::ICMP_SGT) : (u ? P::ICMP_UGE : P::ICMP_SGE);
    (void)node;
    return b.CreateICmp(p, lhs, rhs, "vicmp");
}

llvm::Value* emitSimdUnary(const ASTNode& node, char op, llvm::Value* value, const TypeInfo& type, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    const TypeInfo e = simdElemType(type);
    if (op == '+') return value;
    if (op == '~') {
        if (isFloatElem(e)) { node.reportError("浮点 simd 不支持运算符 ~"); return nullptr; }
        return b.CreateNot(value, "vnot");
    }
    if (isBoolElem(e)) { node.reportError("simd<bool, N> 不支持取负，取反用 ~"); return nullptr; }
    return isFloatElem(e) ? b.CreateFNeg(value, "vfneg") : b.CreateNeg(value, "vneg");
}

// 通道下标：常量在编译期检查，变量在运行期检查
static llvm::Value* laneIndex(const ASTNode& node, const Expr* index, int lanes, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    llvm::Value* i = index->codeGen(ctx);
    if (!i) return nullptr;
    i = castTypedValue(i, evaluateExprType(index), TypeInfo{ SymbolKind::Int, {}, 0 }, ctx);
    i = b.CreateSExtOrTrunc(i, b.getInt64Ty());
    if (auto* c = llvm::dyn_cast<llvm::ConstantInt>(i)) {
        if (c->getSExtValue() < 0 || c->getSExtValue() >= lanes) {
            node.reportError("simd 通道下标 " + std::to_string(c->getSExtValue()) + " 超出范围 0.." + std::to_string(lanes - 1));
            return nullptr;
        }
        return i;
    }
    panicIf(node, b.CreateICmpUGE(i, b.getInt64(static_cast<uint64_t>(lanes))), "simd 通道下标越界", ctx);
    return i;
}

llvm::Value* emitSimdLane(const ASTNode& node, llvm::Value* vec, const TypeInfo& type, const Expr* index, CodeGenContext& ctx)
{
    if (!vec) return nullptr;
    llvm::Value* i = laneIndex(node, index, type.lanes, ctx);
    if (!i) return nullptr;
    return ctx.builder.CreateExtractElement(vec, i, "lane");
}

// span / vector 的数据地址和元素个数
static bool memoryOf(const Expr* src, CodeGenContext& ctx, llvm::Value*& data, llvm::Value*& len)
{
    auto& b = ctx.builder;
    const TypeInfo type = evaluateExprType(src);
    llvm::Value* v = src->codeGen(ctx);
    if (!v) return false;
    if (isSpanType(type)) {
        data = b.CreateExtractValue(v, 0, "span.ptr");
        len = b.CreateExtractValue(v, 1, "span.len");
        return true;
    }
    // ABI v1 的 vector：载荷 +8 是缓冲区，+16 是长度；缓冲区的元素从 +32 开始
    len = b.CreateLoad(b.getInt64Ty(), b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), v, 16), "vec.len");
    llvm::Value* buf = b.CreateLoad(b.getPtrTy(), b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), v, 8), "vec.buf");
    data = b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), buf, 32, "vec.data");
    return true;
}

// 读写 [i, i + N)：越界时 panic；返回第 i 个元素的地址
static llvm::Value* laneMemory(const ASTNode& node, const Expr* src, const Expr* index, const TypeInfo& type,
                               CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    llvm::Value *data = nullptr, *len = nullptr;
    if (!memoryOf(src, ctx, data, len)) return nullptr;
    llvm::Value* i = index->codeGen(ctx);
    if (!i) return nullptr;
    i = b.CreateSExtOrTrunc(castTypedValue(i, evaluateExprType(index), TypeInfo{ SymbolKind::Int, {}, 0 }, ctx), b.getInt64Ty());
    const uint64_t n = static_cast<uint64_t>(type.lanes);
    // i 为负（按无符号很大）或 len - i < N 时越界
    llvm::Value* bad = b.CreateOr(b.CreateICmpUGT(i, len), b.CreateICmpULT(b.CreateSub(len, i), b.getInt64(n)));
    panicIf(node, bad, "simd 读写越界", ctx);
    llvm::Type* elemTy = typeInfoToLLVMValueType(simdElemType(type), ctx.context);
    return b.CreateInBoundsGEP(elemTy, data, i, "simd.addr");
}

static llvm::Align elemAlign(const TypeInfo& type, CodeGenContext& ctx)
{
    return llvm::Align(std::max<uint64_t>(1, getTypeAllocSize(simdElemType(type), ctx)));
}

llvm::Value* SimdExpr::codeGen(CodeGenContext& ctx) const
{
    auto& b = ctx.builder;
    llvm::Type* vecTy = simdLLVMType(type, ctx.context);
    const TypeInfo e = simdElemType(type);
    const auto arg = [&](size_t i) { return args->args[i].get(); };
    if (op.empty()) {
        llvm::Value* v = llvm::PoisonValue::get(vecTy);
        for (size_t i = 0; i < args->args.size(); ++i) {
            llvm::Value* x = emitConvertedValue(*this, arg(i), e, ctx);
            if (!x) return nullptr;
            v = b.CreateInsertElement(v, x, b.getInt64(i));
        }
        return v;
    }
    if (op == "splat") {
        llvm::Value* x = emitConvertedValue(*this, arg(0), e, ctx);
        return x ? b.CreateVectorSplat(static_cast<unsigned>(type.lanes), x, "splat") : nullptr;
    }
    if (op == "load") {
        llvm::Value* p = laneMemory(*this, arg(0), arg(1), type, ctx);
        return p ? b.CreateAlignedLoad(vecTy, p, elemAlign(type, ctx), "simd.load") : nullptr;
    }
    // from：逐通道换成 T
    const TypeInfo srcType = evaluateExprType(arg(0));
    const TypeInfo s = simdElemType(srcType);
    llvm::Value* v = arg(0)->codeGen(ctx);
    if (!v) return nullptr;
    if (isBoolElem(e)) {
        llvm::Value* zero = llvm::Constant::getNullValue(v->getType());
        return isFloatElem(s) ? b.CreateFCmpUNE(v, zero) : b.CreateICmpNE(v, zero);
    }
    if (isFloatElem(e)) {
        if (isFloatElem(s)) return b.CreateFPCast(v, vecTy);
        return (s.isUnsigned || isBoolElem(s)) ? b.CreateUIToFP(v, vecTy) : b.CreateSIToFP(v, vecTy);
    }
    if (isFloatElem(s)) {
        // 超出范围时取最近的可表示值，NaN 为 0（与未定义行为的 fptosi 不同）
        return b.CreateIntrinsic(e.isUnsigned ? llvm::Intrinsic::fptoui_sat : llvm::Intrinsic::fptosi_sat,
                                 { vecTy, v->getType() }, { v });
    }
    return b.CreateIntCast(v, vecTy, !(s.isUnsigned || isBoolElem(s)), "simd.from");
}

void SimdExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Simd(" << describeType(type) << (op.empty() ? "" : "." + op) << ")" << std::endl;
    if (args) for (const auto& a : args->args) a->print(indent + 2);
}

SimdExpr::SimdExpr(TypeInfo type, std::string op, std::unique_ptr<ArgList> args)
    : type(std::move(type)), op(std::move(op)), args(args ? std::move(args) : std::make_unique<ArgList>(std::vector<std::unique_ptr<Expr>>{})) {}

// ===== 方法 =====

TypeInfo simdMethodType(const MethodCallExpr& call, const TypeInfo& type)
{
    const std::string& name = call.method->ident;
    if (name == "sum" || name == "reduce_min" || name == "reduce_max") return simdElemType(type);
    if (name == "any" || name == "all") {
        TypeInfo b{ SymbolKind::Int, {}, 0 };
        b.intBits = 1;
        b.isUnsigned = true;
        return b;
    }
    if (name == "store") {
        TypeInfo v{ SymbolKind::Invalid, {}, 0 };
        v.isVoid = true;
        return v;
    }
    if (name == "select" && call.args) {
        for (const auto& a : call.args->args) {
            const TypeInfo t = evaluateExprType(a.get());
            if (isSimdType(t)) return plain(t);
        }
        return TypeInfo{ SymbolKind::Invalid, {}, 0 };
    }
    return plain(type);
}

llvm::Value* emitSimdMethod(const MethodCallExpr& call, const TypeInfo& type, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    const std::string& name = call.method->ident;
    const TypeInfo e = simdElemType(type);
    const auto arg = [&](size_t i) { return call.args->args[i].get(); };
    llvm::Value* v = call.target->codeGen(ctx);
    if (!v) return nullptr;
    const bool flt = isFloatElem(e);
    const bool u = e.isUnsigned;
    const auto other = [&](size_t i, const TypeInfo& as) {
        return lanesOf(arg(i)->codeGen(ctx), evaluateExprType(arg(i)), as, ctx);
    };
    using I = llvm::Intrinsic::ID;
    const auto unary = [&](I id) { return b.CreateUnaryIntrinsic(id, v); };
    if (name == "sum") {
        if (!flt) return b.CreateAddReduce(v);
        llvm::Value* r = b.CreateFAddReduce(llvm::ConstantFP::getNegativeZero(e.floatBits == 64 ? b.getDoubleTy() : b.getFloatTy()), v);
        llvm::cast<llvm::Instruction>(r)->setHasAllowReassoc(true); // 按树形相加，不必按通道顺序
        return r;
    }
    if (name == "reduce_min") return flt ? b.CreateFPMinReduce(v) : b.CreateIntMinReduce(v, !u);
    if (name == "reduce_max") return flt ? b.CreateFPMaxReduce(v) : b.CreateIntMaxReduce(v, !u);
    if (name == "any") return b.CreateOrReduce(v);
    if (name == "all") return b.CreateAndReduce(v);
    if (name == "min" || name == "max") {
        llvm::Value* o = other(0, type);
        if (!o) return nullptr;
        const bool mn = name == "min";
        I id = flt ? (mn ? llvm::Intrinsic::minnum : llvm::Intrinsic::maxnum)
                   : u ? (mn ? llvm::Intrinsic::umin : llvm::Intrinsic::umax) : (mn ? llvm::Intrinsic::smin : llvm::Intrinsic::smax);
        return b.CreateBinaryIntrinsic(id, v, o);
    }
    if (name == "abs") {
        if (flt) return unary(llvm::Intrinsic::fabs);
        if (u) return v;
        return b.CreateBinaryIntrinsic(llvm::Intrinsic::abs, v, b.getFalse());
    }
    if (name == "sqrt") return unary(llvm::Intrinsic::sqrt);
    if (name == "floor") return unary(llvm::Intrinsic::floor);
    if (name == "ceil") return unary(llvm::Intrinsic::ceil);
    if (name == "round") return unary(llvm::Intrinsic::round);
    if (name == "fma") {
        llvm::Value* m = other(0, type);
        llvm::Value* a = other(1, type);
        if (!m || !a) return nullptr;
        return b.CreateIntrinsic(llvm::Intrinsic::fma, { v->getType() }, { v, m, a });
    }
    if (name == "with") {
        llvm::Value* i = laneIndex(call, arg(0), type.lanes, ctx);
        llvm::Value* x = i ? emitConvertedValue(call, arg(1), e, ctx) : nullptr;
        return x ? b.CreateInsertElement(v, x, i) : nullptr;
    }
    if (name == "select") {
        const TypeInfo result = simdMethodType(call, type);
        llvm::Value* x = other(0, result);
        llvm::Value* y = x ? other(1, result) : nullptr;
        return y ? b.CreateSelect(v, x, y, "vselect") : nullptr;
    }
    if (name == "store") {
        llvm::Value* p = laneMemory(call, arg(0), arg(1), type, ctx);
        if (!p) return nullptr;
        b.CreateAlignedStore(v, p, elemAlign(type, ctx));
        return b.getInt32(0);
    }
    call.reportError("simd 没有方法 ." + name + "()");
    return nullptr;
}
