#include "ast.h"
#include "codegen_utils.h"
#include "debuginfo.h"
#include <algorithm>
#include <functional>
#include <set>
#include <tuple>
#include "errorReporter.h"
#include <llvm/IR/Type.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/MDBuilder.h>
#include <unordered_map>
#include <algorithm>

// ===== 全局变量定义 =====
std::unordered_map<std::string, llvm::StructType*> classStructTypes;
std::unordered_map<std::string, std::vector<std::pair<std::string, TypeInfo>>> classFieldLayouts;
std::unordered_map<std::string, std::unordered_map<std::string, TypeInfo>> classMethodReturnTypes;
std::unordered_map<std::string, std::vector<std::string>> classMethodNames;
std::unordered_map<std::string, std::vector<TypeInfo>> memberParamTypes;
std::unordered_map<std::string, std::string> classBases;
std::unordered_map<std::string, std::vector<std::string>> classChildren;
std::unordered_map<std::string, std::unordered_map<std::string, std::string>> classMethodImpls;
std::unordered_map<std::string, std::vector<size_t>> classCtorArities;
std::unordered_map<std::string, std::vector<InterfaceMethodInfo>> interfaceMethods;
std::unordered_map<std::string, std::vector<std::string>> classInterfaces;

bool isInterfaceType(const TypeInfo& type)
{
    return type.kind == SymbolKind::Class && type.pointerLevel == 1 && interfaceMethods.count(type.className);
}

bool implementsInterface(const std::string& cls, const std::string& iface)
{
    for (std::string c = cls; !c.empty();) {
        if (c == iface) return true;
        auto it = classInterfaces.find(c);
        if (it != classInterfaces.end() && std::find(it->second.begin(), it->second.end(), iface) != it->second.end()) return true;
        auto base = classBases.find(c);
        c = base == classBases.end() ? "" : base->second;
    }
    return false;
}

std::vector<std::string> allInterfaces(const std::string& cls)
{
    std::vector<std::string> out;
    for (std::string c = cls; !c.empty();) {
        if (auto it = classInterfaces.find(c); it != classInterfaces.end()) {
            for (const auto& iface : it->second) {
                if (std::find(out.begin(), out.end(), iface) == out.end()) out.push_back(iface);
            }
        }
        auto base = classBases.find(c);
        c = base == classBases.end() ? "" : base->second;
    }
    return out;
}

// 类的结构体类型；多返回值的匿名类在首次使用时创建
static llvm::StructType* classStruct(const TypeInfo& type, llvm::LLVMContext& ctx)
{
    auto it = classStructTypes.find(type.className);
    if (it != classStructTypes.end()) return it->second;
    if (!isTupleType(type)) return nullptr;
    std::vector<llvm::Type*> fields;
    for (const auto& element : type.typeParams) {
        fields.push_back(typeInfoToLLVMValueType(element, ctx));
        if (!fields.back()) return nullptr;
    }
    return classStructTypes[type.className] = llvm::StructType::create(ctx, fields, type.className);
}

// ===== 运行时函数声明 =====
// 由 tools/gen_runtime_decls.py 从运行时头文件生成，保证与运行时的签名一致

namespace {
struct RuntimeDecl { const char* name; char ret; const char* args; };
const RuntimeDecl runtimeDecls[] = {
#include "runtime_decls.inc"
};
}

static llvm::Type* declType(char code, llvm::LLVMContext& ctx)
{
    switch (code) {
    case 'v': return llvm::Type::getVoidTy(ctx);
    case 'b': return llvm::Type::getInt8Ty(ctx);
    case 'i': return llvm::Type::getInt32Ty(ctx);
    case 'l': return llvm::Type::getInt64Ty(ctx);
    case 'f': return llvm::Type::getFloatTy(ctx);
    case 'd': return llvm::Type::getDoubleTy(ctx);
    default:  return llvm::PointerType::get(ctx, 0);
    }
}

void declareRuntime(CodeGenContext& ctx)
{
    if (ctx.module.getFunction("vlang_retain")) return;
    for (const auto& decl : runtimeDecls) {
        std::vector<llvm::Type*> args;
        for (const char* c = decl.args; *c; ++c) args.push_back(declType(*c, ctx.context));
        ctx.module.getOrInsertFunction(decl.name, llvm::FunctionType::get(declType(decl.ret, ctx.context), args, false));
    }
    auto* p = llvm::PointerType::get(ctx.context, 0);
    auto* i32 = llvm::Type::getInt32Ty(ctx.context);
    auto* i64 = llvm::Type::getInt64Ty(ctx.context);
    ctx.module.getOrInsertFunction("malloc", llvm::FunctionType::get(p, { i64 }, false));
    ctx.module.getOrInsertFunction("free", llvm::FunctionType::get(llvm::Type::getVoidTy(ctx.context), { p }, false));
    ctx.module.getOrInsertFunction("strlen", llvm::FunctionType::get(i64, { p }, false));
    ctx.module.getOrInsertFunction("strcmp", llvm::FunctionType::get(i32, { p, p }, false));
    ctx.module.getOrInsertFunction("memcpy", llvm::FunctionType::get(p, { p, p, i64 }, false));
    ctx.module.getOrInsertFunction("snprintf", llvm::FunctionType::get(i32, { p, i64, p }, true));
}

void ensureStringRuntimeDeclared(CodeGenContext& ctx)
{
    declareRuntime(ctx);
}

// ===== 内部工具函数 =====
static llvm::Type* wrapPointer(llvm::Type* base, int pointerLevel)
{
    for (int i = 0; i < pointerLevel; ++i) {
        base = llvm::PointerType::getUnqual(base->getContext());
    }
    return base;
}

llvm::Type* buildArrayType(llvm::Type* elementType, const std::vector<int>& dims)
{
    llvm::Type* arrayType = elementType;
    for (auto it = dims.rbegin(); it != dims.rend(); ++it) {
        arrayType = llvm::ArrayType::get(arrayType, *it);
    }
    return arrayType;
}

std::unordered_map<std::string, std::vector<int64_t>> enumValidValues;
std::unordered_map<std::string, TaggedEnumLayout> taggedEnumLayouts;
std::unordered_set<std::string> structTypeNames;

bool isTaggedEnumType(const TypeInfo& type)
{
    return type.kind == SymbolKind::Enum && type.pointerLevel == 0 && taggedEnumLayouts.count(type.className) > 0;
}

llvm::StructType* getTaggedEnumStructType(const std::string& enumName, llvm::LLVMContext& ctx)
{
    auto it = taggedEnumLayouts.find(enumName);
    if (it == taggedEnumLayouts.end()) return nullptr;
    auto& info = it->second;
    if (info.enumStructTy && !info.enumStructTy->isOpaque()) return info.enumStructTy;
    if (!info.enumStructTy) info.enumStructTy = llvm::StructType::create(ctx, "enum." + enumName);

    // 计算所有变体负载的最大大小与最大对齐
    uint64_t maxSize = 0, maxAlign = 1;
    // 使用标准 64 位 C ABI 估算，避免 DataLayout 依赖
    auto alignUp = [](uint64_t v, uint64_t a) -> uint64_t { return a > 1 ? ((v + a - 1) / a) * a : v; };
    std::function<std::pair<uint64_t, uint64_t>(llvm::Type*)> llvmSizeAlign = [&](llvm::Type* t) -> std::pair<uint64_t, uint64_t> {
        if (t->isPointerTy()) return { 8, 8 };
        if (t->isDoubleTy()) return { 8, 8 };
        if (t->isFloatTy()) return { 4, 4 };
        if (t->isIntegerTy()) {
            uint64_t b = t->getIntegerBitWidth() <= 8 ? 1 : t->getIntegerBitWidth() / 8;
            return { b, b };
        }
        if (auto* at = llvm::dyn_cast<llvm::ArrayType>(t)) {
            auto [es, ea] = llvmSizeAlign(at->getElementType());
            return { es * at->getNumElements(), ea };
        }
        if (auto* st = llvm::dyn_cast<llvm::StructType>(t)) {
            uint64_t off = 0, ma = 1;
            for (unsigned i = 0; i < st->getNumElements(); ++i) {
                auto [fs, fa] = llvmSizeAlign(st->getElementType(i));
                if (!st->isPacked()) off = alignUp(off, fa);
                off += fs;
                if (!st->isPacked() && fa > ma) ma = fa;
            }
            return { alignUp(off, ma), ma };
        }
        return { 8, 8 };
    };
    for (auto& v : info.variants) {
        if (v.fields.empty()) continue;
        std::vector<llvm::Type*> ftys;
        for (const auto& [fn, ft] : v.fields) {
            (void)fn;
            llvm::Type* lt = typeInfoToLLVMValueType(ft, ctx);
            ftys.push_back(lt ? lt : llvm::Type::getInt32Ty(ctx));
        }
        v.payloadStructTy = llvm::StructType::get(ctx, ftys, false);
        auto [sz, al] = llvmSizeAlign(v.payloadStructTy);
        if (sz > maxSize) maxSize = sz;
        if (al > maxAlign) maxAlign = al;
    }
    info.payloadSize = maxSize;
    info.payloadAlign = maxAlign;
    uint64_t total = alignUp(std::max<uint64_t>(maxSize, 1), maxAlign);
    uint64_t unit = maxAlign >= 8 ? 8 : maxAlign >= 4 ? 4 : maxAlign >= 2 ? 2 : 1;
    llvm::Type* unitTy = llvm::Type::getIntNTy(ctx, static_cast<unsigned>(unit * 8));
    llvm::Type* payloadArr = llvm::ArrayType::get(unitTy, total / unit);
    info.enumStructTy->setBody({ llvm::Type::getInt32Ty(ctx), payloadArr }, false);
    return info.enumStructTy;
}
std::unordered_set<std::string> unionTypeNames;
std::unordered_map<std::string, bool> structPackedMap;
std::unordered_map<std::string, uint64_t> structAlignMap;

llvm::Value* emitStructZeroInit(const ASTNode& node, const std::string& structName, CodeGenContext& ctx)
{
    llvm::StructType* sty = classStructTypes[structName];
    if (!sty) {
        node.reportError("无法找到结构体布局：" + structName);
        return nullptr;
    }
    TypeInfo stType{ SymbolKind::Class, {}, 0, false, structName };
    llvm::AllocaInst* slot = createEntryAlloca(ctx, sty, structName + ".zero");
    if (auto it = structAlignMap.find(structName); it != structAlignMap.end() && it->second > 0) {
        slot->setAlignment(llvm::Align(it->second));
    }
    emitDefaultInit(slot, stType, ctx, true);
    return trackOwned(ctx.builder.CreateLoad(sty, slot, structName + ".val"), stType, ctx);
}

llvm::Value* emitEnumCast(const ASTNode& node, const SymbolInfo* enumSym, const ArgList* args, CodeGenContext& ctx)
{
    if (!enumSym || !args || args->args.size() != 1) {
        node.reportError("枚举转换需要 1 个整数参数");
        return nullptr;
    }
    const Expr* argExpr = args->args[0].get();
    llvm::Value* raw = argExpr->codeGen(ctx);
    if (!raw) return nullptr;
    TypeInfo dstType = typeInfoFromSymbol(enumSym);
    llvm::Value* val = castTypedValue(raw, evaluateExprType(argExpr), dstType, ctx);
    auto it = enumValidValues.find(enumSym->className);
    if (it == enumValidValues.end() || it->second.empty()) return val;

    auto& b = ctx.builder;
    llvm::Function* fn = b.GetInsertBlock()->getParent();
    llvm::BasicBlock* okBB = llvm::BasicBlock::Create(ctx.context, "enum.ok", fn);
    llvm::BasicBlock* badBB = llvm::BasicBlock::Create(ctx.context, "enum.bad", fn);
    auto* intTy = llvm::cast<llvm::IntegerType>(val->getType());
    llvm::SwitchInst* sw = b.CreateSwitch(val, badBB, static_cast<unsigned>(it->second.size()));
    std::set<uint64_t> seen;
    for (int64_t v : it->second) {
        uint64_t bits = static_cast<uint64_t>(v);
        if (intTy->getBitWidth() < 64) bits &= (1ULL << intTy->getBitWidth()) - 1;
        if (seen.insert(bits).second) {
            sw->addCase(llvm::ConstantInt::get(intTy, bits, !enumSym->isUnsigned), okBB);
        }
    }
    b.SetInsertPoint(badBB);
    std::string msg = "invalid enum value for " + enumSym->className;
    b.CreateCall(runtimeFn(ctx, "vlang_panic", b.getVoidTy(), { b.getPtrTy() }),
                 { b.CreateGlobalString(msg, ".enum.panic") });
    b.CreateUnreachable();

    b.SetInsertPoint(okBB);
    return val;
}

TypeInfo arrayElemType(const TypeInfo& type)
{
    if (!type.typeParams.empty()) return type.typeParams[0];
    TypeInfo elem{ type.isFloat ? SymbolKind::Float : SymbolKind::Int, {}, 0, type.isFloat };
    elem.intBits = type.intBits;
    elem.isUnsigned = type.isUnsigned;
    elem.floatBits = type.floatBits;
    return elem;
}

bool isSpanType(const TypeInfo& type)
{
    return type.kind == SymbolKind::Span && type.pointerLevel == 0;
}

TypeInfo spanElemType(const TypeInfo& type)
{
    return type.typeParams.empty() ? TypeInfo{ SymbolKind::Int, {}, 0 } : type.typeParams[0];
}

bool isRawPtrType(const TypeInfo& type)
{
    return type.kind == SymbolKind::RawPtr && type.pointerLevel == 0 && type.className != "cfunc";
}

bool isCFuncType(const TypeInfo& type)
{
    return type.kind == SymbolKind::RawPtr && type.pointerLevel == 0 && type.className == "cfunc";
}

TypeInfo makeCFuncType(const TypeInfo& returnType, const std::vector<TypeInfo>& params)
{
    TypeInfo type{ SymbolKind::RawPtr, {}, 0, false, "cfunc" };
    type.typeParams.push_back(returnType);
    type.typeParams.insert(type.typeParams.end(), params.begin(), params.end());
    return type;
}

TypeInfo rawPtrElemType(const TypeInfo& type)
{
    return type.typeParams.empty() ? TypeInfo{ SymbolKind::Int, {}, 0 } : type.typeParams[0];
}

llvm::StructType* vlangSpanType(llvm::LLVMContext& ctx)
{
    if (auto* ty = llvm::StructType::getTypeByName(ctx, "__VlangSpan")) return ty;
    auto* p = llvm::PointerType::getUnqual(ctx);
    return llvm::StructType::create(ctx, { p, llvm::Type::getInt64Ty(ctx), p }, "__VlangSpan");
}

static bool isValueAggregate(const TypeInfo& type)
{
    return isClassValueType(type) || (type.kind == SymbolKind::Array && type.pointerLevel == 0) || isTaggedEnumType(type);
}

static llvm::Type* scalarLLVMType(const TypeInfo& typeInfo, llvm::LLVMContext& ctx)
{
    if (typeInfo.kind == SymbolKind::Float || typeInfo.isFloat) {
        return typeInfo.floatBits == 64 ? llvm::Type::getDoubleTy(ctx) : llvm::Type::getFloatTy(ctx);
    }
    return llvm::Type::getIntNTy(ctx, typeInfo.intBits);
}

llvm::Type* simdLLVMType(const TypeInfo& type, llvm::LLVMContext& ctx)
{
    if (type.typeParams.empty() || type.lanes == 0 || type.lanes == -1) return nullptr;
    if (type.lanes < 0) {
        return llvm::ScalableVectorType::get(scalarLLVMType(type.typeParams[0], ctx), static_cast<unsigned>(-type.lanes));
    }
    return llvm::FixedVectorType::get(scalarLLVMType(type.typeParams[0], ctx), static_cast<unsigned>(type.lanes));
}

llvm::Type* typeInfoToLLVMType(const TypeInfo& typeInfo, llvm::LLVMContext& ctx, bool decayArrayToPointer)
{
    if (typeInfo.isVoid && typeInfo.pointerLevel == 0) {
        return llvm::Type::getVoidTy(ctx);
    }

    if (typeInfo.pointerLevel > 0 && typeInfo.kind != SymbolKind::Array) {
        return llvm::PointerType::get(ctx, 0);
    }

    llvm::Type* baseType = nullptr;
    llvm::Type* scalarType = scalarLLVMType(typeInfo, ctx);

    if (typeInfo.kind == SymbolKind::Int || typeInfo.kind == SymbolKind::Float) {
        baseType = scalarType;
    } else if (typeInfo.kind == SymbolKind::Enum) {
        baseType = isTaggedEnumType(typeInfo) ? static_cast<llvm::Type*>(getTaggedEnumStructType(typeInfo.className, ctx)) : scalarType;
    } else if (typeInfo.kind == SymbolKind::Array) {
        (void)decayArrayToPointer;
        llvm::Type* elemTy = typeInfoToLLVMValueType(arrayElemType(typeInfo), ctx);
        baseType = elemTy ? buildArrayType(elemTy, typeInfo.dims) : nullptr;
    } else if (typeInfo.kind == SymbolKind::Pointer) {
        baseType = scalarType;
    } else if (typeInfo.kind == SymbolKind::Class) {
        baseType = classStruct(typeInfo, ctx);
    } else if (typeInfo.kind == SymbolKind::Enum) {
        baseType = isTaggedEnumType(typeInfo) ? static_cast<llvm::Type*>(getTaggedEnumStructType(typeInfo.className, ctx)) : scalarType;
    } else if (typeInfo.kind == SymbolKind::Span) {
        baseType = vlangSpanType(ctx);
    } else if (typeInfo.kind == SymbolKind::Simd) {
        baseType = simdLLVMType(typeInfo, ctx);
    } else if (typeInfo.kind == SymbolKind::RawPtr) {
        baseType = llvm::PointerType::getUnqual(ctx);
    } else if (typeInfo.kind == SymbolKind::String || typeInfo.kind == SymbolKind::Weak
            || typeInfo.kind == SymbolKind::Vector || typeInfo.kind == SymbolKind::Map
            || typeInfo.kind == SymbolKind::Deque  || typeInfo.kind == SymbolKind::Queue
            || typeInfo.kind == SymbolKind::Channel || typeInfo.kind == SymbolKind::Sync) {
        // 字符串、容器、同步类型与 weak 都是引用
        baseType = llvm::PointerType::getUnqual(ctx);
    }

    if (!baseType) return nullptr;

    int wrapTimes = typeInfo.pointerLevel;
    if (typeInfo.kind == SymbolKind::Array && decayArrayToPointer && wrapTimes > 0) {
        // 数组已经退化为指针，额外的指针层级需要在此基础上继续包裹
        wrapTimes -= 1;
    }
    return wrapPointer(baseType, wrapTimes);
}

llvm::Type* typeInfoToLLVMValueType(const TypeInfo& typeInfo, llvm::LLVMContext& ctx)
{
    // 指针与所指类型无关（不透明指针），因此不要求类已经定义
    if (typeInfo.pointerLevel > 0 && typeInfo.kind != SymbolKind::Array) {
        return llvm::PointerType::get(ctx, 0);
    }
    llvm::Type* scalarType = scalarLLVMType(typeInfo, ctx);

    if (typeInfo.kind == SymbolKind::Pointer) {
        return wrapPointer(scalarType, std::max(1, typeInfo.pointerLevel));
    }

    llvm::Type* baseType = nullptr;
    if (typeInfo.kind == SymbolKind::Array) {
        llvm::Type* elemTy = typeInfoToLLVMValueType(arrayElemType(typeInfo), ctx);
        baseType = elemTy ? buildArrayType(elemTy, typeInfo.dims) : nullptr;
    } else if (typeInfo.kind == SymbolKind::Class) {
        baseType = classStruct(typeInfo, ctx);
    } else if (typeInfo.kind == SymbolKind::Enum) {
        baseType = isTaggedEnumType(typeInfo) ? static_cast<llvm::Type*>(getTaggedEnumStructType(typeInfo.className, ctx)) : scalarType;
    } else if (typeInfo.kind == SymbolKind::Span) {
        baseType = vlangSpanType(ctx);
    } else if (typeInfo.kind == SymbolKind::Simd) {
        baseType = simdLLVMType(typeInfo, ctx);
    } else if (typeInfo.kind == SymbolKind::RawPtr) {
        baseType = llvm::PointerType::getUnqual(ctx);
    } else if (typeInfo.kind == SymbolKind::String || typeInfo.kind == SymbolKind::Weak
            || typeInfo.kind == SymbolKind::Vector || typeInfo.kind == SymbolKind::Map
            || typeInfo.kind == SymbolKind::Deque  || typeInfo.kind == SymbolKind::Queue
            || typeInfo.kind == SymbolKind::Channel || typeInfo.kind == SymbolKind::Sync) {
        baseType = llvm::PointerType::getUnqual(ctx);
    } else {
        baseType = scalarType;
    }

    if (!baseType) return nullptr;

    return wrapPointer(baseType, typeInfo.pointerLevel);
}

llvm::Value* castValueToType(llvm::Value* value, llvm::Type* targetType, CodeGenContext& ctx)
{
    if (!value || !targetType) return value;
    llvm::Type* srcType = value->getType();
    if (srcType == targetType) return value;

    if (targetType->isFloatingPointTy()) {
        if (srcType->isIntegerTy()) {
            // bool / byte 默认按无符号，其余按有符号（有类型信息时优先走 castTypedValue）
            return srcType->getIntegerBitWidth() < 32
                ? ctx.builder.CreateUIToFP(value, targetType, "uitofp")
                : ctx.builder.CreateSIToFP(value, targetType, "sitofp");
        }
        if (srcType->isFloatingPointTy()) {
            return ctx.builder.CreateFPCast(value, targetType, "fpc");
        }
    }

    if (targetType->isIntegerTy(1)) {
        // 转为 bool：非零即真
        if (srcType->isFloatingPointTy()) {
            return ctx.builder.CreateFCmpUNE(value, llvm::ConstantFP::get(srcType, 0.0), "tobool");
        }
        if (srcType->isIntegerTy() || srcType->isPointerTy()) {
            return ctx.builder.CreateICmpNE(value, llvm::Constant::getNullValue(srcType), "tobool");
        }
    }

    if (targetType->isIntegerTy()) {
        if (srcType->isFloatingPointTy()) {
            return ctx.builder.CreateFPToSI(value, targetType, "fptosi");
        }
        if (srcType->isIntegerTy()) {
            return ctx.builder.CreateIntCast(value, targetType, srcType->getIntegerBitWidth() >= 32, "intcast");
        }
        if (srcType->isPointerTy()) {
            unsigned ptrBits = ctx.module.getDataLayout().getPointerSizeInBits();
            llvm::IntegerType* ptrIntTy = llvm::IntegerType::get(ctx.context, ptrBits ? ptrBits : 64);
            llvm::Value* casted = ctx.builder.CreatePtrToInt(value, ptrIntTy, "ptrtoint");
            if (ptrIntTy != targetType) {
                casted = ctx.builder.CreateIntCast(casted, targetType, true, "intcast");
            }
            return casted;
        }
    }

    if (targetType->isPointerTy() && srcType->isPointerTy()) {
        return ctx.builder.CreateBitCast(value, targetType, "bitcast");
    }

    if (targetType->isPointerTy() && srcType->isIntegerTy()) {
        unsigned ptrBits = ctx.module.getDataLayout().getPointerSizeInBits();
        llvm::IntegerType* ptrIntTy = llvm::IntegerType::get(ctx.context, ptrBits ? ptrBits : 64);
        llvm::Value* casted = value;
        if (srcType != ptrIntTy) {
            casted = ctx.builder.CreateIntCast(value, ptrIntTy, true, "intcast");
        }
        return ctx.builder.CreateIntToPtr(casted, targetType, "inttoptr");
    }

    return value;
}

llvm::Value* defaultValueForType(const TypeInfo& typeInfo, CodeGenContext& ctx)
{
    llvm::Type* llvmTy = typeInfoToLLVMValueType(typeInfo, ctx.context);
    if (!llvmTy) {
        return llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx.context), 0);
    }

    if (llvmTy->isPointerTy()) {
        return llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(llvmTy));
    }
    if (llvmTy->isFloatingPointTy()) {
        return llvm::ConstantFP::get(llvmTy, 0.0);
    }
    if (llvmTy->isIntegerTy()) {
        return llvm::ConstantInt::get(llvmTy, 0);
    }
    if (llvmTy->isAggregateType()) {
        return llvm::ConstantAggregateZero::get(llvmTy);
    }
    return llvm::UndefValue::get(llvmTy);
}

std::string buildCtorName(const std::string& className, size_t paramCount)
{
    return className + ".__ctor" + std::to_string(paramCount);
}

std::string buildDtorName(const std::string& className)
{
    return className + ".__dtor";
}

TypeInfo typeInfoFromSymbol(const SymbolInfo* symbol)
{
    if (!symbol) return TypeInfo{};
    if (symbol->kind == SymbolKind::Function) return makeFuncType(symbol->returnType, symbol->paramTypes);
    TypeInfo ti{ symbol->kind, symbol->dimensions, symbol->pointerLevel, symbol->isFloat, symbol->className };
    ti.typeParams = symbol->typeParams;
    ti.lanes = symbol->lanes;
    ti.intBits = symbol->intBits;
    ti.isUnsigned = symbol->isUnsigned;
    ti.floatBits = symbol->floatBits;
    ti.isConst = symbol->isConst;
    ti.isReadonly = symbol->isReadonly;
    return ti;
}

llvm::Value* castTypedValue(llvm::Value* value, const TypeInfo& srcType, const TypeInfo& dstType, CodeGenContext& ctx)
{
    llvm::Type* targetType = typeInfoToLLVMValueType(dstType, ctx.context);
    if (!value || !targetType) return value;
    llvm::Type* srcTy = value->getType();
    if (srcTy == targetType) return value;

    const bool srcKnown = srcType.kind != SymbolKind::Invalid;
    const bool srcUnsigned = srcKnown ? (srcType.isUnsigned || srcType.intBits == 1) : (srcTy->isIntegerTy() && srcTy->getIntegerBitWidth() < 32);

    if (targetType->isFloatingPointTy()) {
        if (srcTy->isIntegerTy()) {
            return srcUnsigned
                ? ctx.builder.CreateUIToFP(value, targetType, "uitofp")
                : ctx.builder.CreateSIToFP(value, targetType, "sitofp");
        }
        if (srcTy->isFloatingPointTy()) {
            return ctx.builder.CreateFPCast(value, targetType, "fpc");
        }
    }
    if (targetType->isIntegerTy(1)) {
        if (srcTy->isFloatingPointTy()) {
            return ctx.builder.CreateFCmpUNE(value, llvm::ConstantFP::get(srcTy, 0.0), "tobool");
        }
        if (srcTy->isIntegerTy() || srcTy->isPointerTy()) {
            return ctx.builder.CreateICmpNE(value, llvm::Constant::getNullValue(srcTy), "tobool");
        }
    }
    if (targetType->isIntegerTy()) {
        if (srcTy->isFloatingPointTy()) {
            return dstType.isUnsigned
                ? ctx.builder.CreateFPToUI(value, targetType, "fptoui")
                : ctx.builder.CreateFPToSI(value, targetType, "fptosi");
        }
        if (srcTy->isIntegerTy()) {
            return ctx.builder.CreateIntCast(value, targetType, !srcUnsigned, "intcast");
        }
        if (srcTy->isPointerTy()) {
            unsigned ptrBits = ctx.module.getDataLayout().getPointerSizeInBits();
            llvm::IntegerType* ptrIntTy = llvm::IntegerType::get(ctx.context, ptrBits ? ptrBits : 64);
            llvm::Value* casted = ctx.builder.CreatePtrToInt(value, ptrIntTy, "ptrtoint");
            if (ptrIntTy != targetType) {
                casted = ctx.builder.CreateIntCast(casted, targetType, !dstType.isUnsigned, "intcast");
            }
            return casted;
        }
    }
    if (targetType->isPointerTy()) {
        if (srcTy->isPointerTy()) return value;
        if (srcTy->isIntegerTy()) {
            llvm::Value* wide = ctx.builder.CreateIntCast(value, ctx.builder.getInt64Ty(), false, "zext.ptr");
            return ctx.builder.CreateIntToPtr(wide, targetType, "inttoptr");
        }
    }
    return castValueToType(value, targetType, ctx);
}

TypeInfo evaluateExprType(const Expr* expr)
{
    if (auto* ref = dynamic_cast<const ExprRef*>(expr)) return evaluateExprType(ref->target);
    if (auto* b = dynamic_cast<const BinaryExpr*>(expr); b && b->overload) return evaluateExprType(b->overload.get());
    if (auto* u = dynamic_cast<const UnaryExpr*>(expr); u && u->overload) return evaluateExprType(u->overload.get());
    if (auto* a = dynamic_cast<const ArraySubscriptExpr*>(expr); a && a->overload) return evaluateExprType(a->overload.get());
    if (!expr) return TypeInfo{ SymbolKind::Invalid, {}, 0 };
    if (auto num = dynamic_cast<const NumberExpr*>(expr)) {
        TypeInfo type{ SymbolKind::Int, {}, 0, false, "" };
        if (num->intBits) {
            type.intBits = num->intBits;
            if (num->intBits == 1 || num->intBits == 8) type.isUnsigned = true;
        }
        else if (num->value != static_cast<int32_t>(num->value)) type.intBits = 64;
        return type;
    }
    if (dynamic_cast<const FloatNumberExpr*>(expr)) {
        return TypeInfo{ SymbolKind::Float, {}, 0, true };
    }
    if (dynamic_cast<const NilExpr*>(expr)) {
        return TypeInfo{ SymbolKind::Pointer, {}, 1, false };
    }
    if (dynamic_cast<const StringLiteralExpr*>(expr)) {
        return TypeInfo{ SymbolKind::String, {}, 0, false };
    }
    if (dynamic_cast<const FormatExpr*>(expr)) return TypeInfo{ SymbolKind::String, {}, 0, false };
    if (dynamic_cast<const PrintExpr*>(expr)) {
        TypeInfo type{ SymbolKind::Invalid, {}, 0 };
        type.isVoid = true;
        return type;
    }
    if (auto* list = dynamic_cast<const ListExpr*>(expr)) return list->type;
    if (auto* cinit = dynamic_cast<const ContainerInitExpr*>(expr)) return cinit->type;
    if (auto* castExpr = dynamic_cast<const CastExpr*>(expr)) return castExpr->targetType;
    if (auto* sinit = dynamic_cast<const StructInitExpr*>(expr)) return sinit->resolvedType;
    if (dynamic_cast<const JobExpr*>(expr)) {
        TypeInfo job{ SymbolKind::Sync, {}, 0 };
        job.className = "job";
        return job;
    }
    if (auto* sx = dynamic_cast<const SimdExpr*>(expr)) {
        if (sx->op == "active") return simdMaskType(sx->type.lanes);
        if (sx->op == "lanes") return TypeInfo{ SymbolKind::Int, {}, 0 };
        return sx->type;
    }
    if (dynamic_cast<const LayoutQueryExpr*>(expr)) {
        TypeInfo usizeTy{ SymbolKind::Int, {}, 0 };
        usizeTy.intBits = 64;
        usizeTy.isUnsigned = true;
        return usizeTy;
    }
    if (dynamic_cast<const ReadlnExpr*>(expr)) {
        return TypeInfo{ SymbolKind::String, {}, 0, false };
    }
    if (dynamic_cast<const TypenameExpr*>(expr)) {
        return TypeInfo{ SymbolKind::String, {}, 0, false };
    }
    if (dynamic_cast<const FieldCountExpr*>(expr)) {
        return TypeInfo{ SymbolKind::Int, {}, 0, false };
    }
    if (dynamic_cast<const MethodCountExpr*>(expr)) {
        return TypeInfo{ SymbolKind::Int, {}, 0, false };
    }
    if (dynamic_cast<const FieldNameExpr*>(expr)) {
        return TypeInfo{ SymbolKind::String, {}, 0, false };
    }
    if (dynamic_cast<const MethodNameExpr*>(expr)) {
        return TypeInfo{ SymbolKind::String, {}, 0, false };
    }
    if (dynamic_cast<const InvokeExpr*>(expr)) {
        return TypeInfo{ SymbolKind::Int, {}, 0, false };
    }
    if (auto ident = dynamic_cast<const IdentExpr*>(expr)) {
        SymbolInfo* symbol = identSymbol(ident);
        if (symbol) return typeInfoFromSymbol(symbol);
        return TypeInfo{ SymbolKind::Int, {}, 0 };
    }
    if (auto arrayExpr = dynamic_cast<const ArraySubscriptExpr*>(expr)) {
        return subscriptElemType(evaluateExprType(arrayExpr->array.get()));
    }
    if (auto* cond = dynamic_cast<const BoolExpr*>(expr); cond && cond->lhs) {
        const TypeInfo l = evaluateExprType(cond->lhs.get());
        const TypeInfo r = cond->rhs ? evaluateExprType(cond->rhs.get()) : l;
        if (isSimdType(l) || isSimdType(r)) return simdMaskType(isSimdType(l) ? l.lanes : r.lanes);
    }
    if (dynamic_cast<const BoolExpr*>(expr)) {
        TypeInfo type{ SymbolKind::Int, {}, 0 };
        type.intBits = 1;
        return type;
    }
    if (auto tuple = dynamic_cast<const TupleExpr*>(expr)) return tuple->type;
    if (auto tryExpr = dynamic_cast<const TryExpr*>(expr)) return tryExpr->type;
    if (auto awaitExpr = dynamic_cast<const AwaitExpr*>(expr)) return awaitExpr->type;
    if (dynamic_cast<const CoroFrameExpr*>(expr)) {
        TypeInfo t{ SymbolKind::Int, {}, 0 };
        t.intBits = 64;
        return t;
    }
    if (auto superCall = dynamic_cast<const SuperCallExpr*>(expr)) return superCall->returnType;
    if (auto lambda = dynamic_cast<const LambdaExpr*>(expr)) {
        std::vector<TypeInfo> params;
        if (lambda->params) {
            for (const auto& param : lambda->params->params) params.push_back(param->type);
        }
        return makeFuncType(lambda->returnType, params);
    }
    if (auto valueCall = dynamic_cast<const ValueCallExpr*>(expr)) {
        TypeInfo callee = evaluateExprType(valueCall->callee.get());
        return isFuncValueType(callee) || isCFuncType(callee) ? callee.typeParams[0] : TypeInfo{};
    }
    if (auto addrExpr = dynamic_cast<const AddressOfExpr*>(expr)) {
        TypeInfo baseType = evaluateExprType(addrExpr->target.get());
        if (baseType.kind == SymbolKind::Array) {
            baseType.kind = SymbolKind::Pointer;
            baseType.dims.clear();
        } else if (baseType.kind == SymbolKind::Invalid) {
            baseType.kind = SymbolKind::Pointer;
        }
        baseType.pointerLevel += 1;
        if (baseType.kind == SymbolKind::Int || baseType.kind == SymbolKind::Float) {
            baseType.kind = SymbolKind::Pointer;
        }
        return baseType;
    }
    if (auto derefExpr = dynamic_cast<const DereferenceExpr*>(expr)) {
        TypeInfo baseType = evaluateExprType(derefExpr->pointerExpr.get());
        if (baseType.pointerLevel > 0) {
            baseType.pointerLevel -= 1;
            if (baseType.pointerLevel == 0 && baseType.kind == SymbolKind::Pointer) {
                baseType.kind = baseType.isFloat ? SymbolKind::Float : SymbolKind::Int;
            }
        } else {
            baseType.kind = baseType.isFloat ? SymbolKind::Float : SymbolKind::Int;
        }
        return baseType;
    }
    if (auto binary = dynamic_cast<const BinaryExpr*>(expr)) {
        TypeInfo lhsType = evaluateExprType(binary->lhs.get());
        TypeInfo rhsType = evaluateExprType(binary->rhs.get());
        if (isSimdType(lhsType) || isSimdType(rhsType)) return simdResultType(lhsType, rhsType);
        // 字符串拼接结果为 String
        if (lhsType.kind == SymbolKind::String || rhsType.kind == SymbolKind::String) {
            return TypeInfo{ SymbolKind::String, {}, 0, false };
        }
        bool isFloatResult = lhsType.isFloat || rhsType.isFloat || lhsType.kind == SymbolKind::Float || rhsType.kind == SymbolKind::Float;
        if (isFloatResult) {
            TypeInfo result{ SymbolKind::Float, {}, 0, true };
            int lfb = (lhsType.isFloat || lhsType.kind == SymbolKind::Float) ? lhsType.floatBits : 32;
            int rfb = (rhsType.isFloat || rhsType.kind == SymbolKind::Float) ? rhsType.floatBits : 32;
            result.floatBits = std::max(lfb, rfb);
            return result;
        }
        TypeInfo result{ SymbolKind::Int, {}, 0 };
        const bool isShift = binary->op == 'l' || binary->op == 'r'; // 移位的结果类型只取决于左侧
        result.intBits = std::max({ 32, lhsType.intBits, isShift ? 0 : rhsType.intBits });
        if (isShift) {
            result.isUnsigned = lhsType.isUnsigned && lhsType.intBits >= 32;
        } else {
            bool lu = lhsType.isUnsigned && lhsType.intBits >= 32;
            bool ru = rhsType.isUnsigned && rhsType.intBits >= 32;
            if (lu && ru) result.isUnsigned = true;
            else if (lu && lhsType.intBits >= rhsType.intBits) result.isUnsigned = true;
            else if (ru && rhsType.intBits >= lhsType.intBits) result.isUnsigned = true;
        }
        return result;
    }
    if (auto unary = dynamic_cast<const UnaryExpr*>(expr)) {
        TypeInfo rhsType = evaluateExprType(unary->rhs.get());
        if (isSimdType(rhsType)) return simdResultType(rhsType, rhsType);
        if (rhsType.isFloat || rhsType.kind == SymbolKind::Float) {
            TypeInfo result{ SymbolKind::Float, {}, rhsType.pointerLevel, true };
            result.floatBits = rhsType.floatBits;
            return result;
        }
        TypeInfo result{ SymbolKind::Int, {}, rhsType.pointerLevel };
        result.intBits = std::max(32, rhsType.intBits);
        if (unary->op != '-' && rhsType.isUnsigned && rhsType.intBits >= 32) {
            result.isUnsigned = true;
        }
        return result;
    }
    if (auto member = dynamic_cast<const MemberAccessExpr*>(expr)) {
        if (member->symbol) return typeInfoFromSymbol(member->symbol);
        TypeInfo targetType = evaluateExprType(member->target.get());
        auto layoutIt = classFieldLayouts.find(targetType.className);
        if (layoutIt != classFieldLayouts.end()) {
            auto fit = std::find_if(layoutIt->second.begin(), layoutIt->second.end(), [&](const auto& f){return f.first == member->member->ident;});
            if (fit != layoutIt->second.end()) {
                return fit->second;
            }
        }
        return TypeInfo{ SymbolKind::Invalid, {}, 0 };
    }
    if (auto newExpr = dynamic_cast<const NewExpr*>(expr)) {
        return TypeInfo{ SymbolKind::Class, {}, 1, false, newExpr->className->ident };
    }
    if (auto newArrExpr = dynamic_cast<const NewArrayExpr*>(expr)) {
        return TypeInfo{ SymbolKind::Pointer, {}, 1, newArrExpr->isFloat };
    }
    if (auto methodCall = dynamic_cast<const MethodCallExpr*>(expr)) {
        if (methodCall->function) {
            if (methodCall->function->kind == SymbolKind::Enum) return typeInfoFromSymbol(methodCall->function);
            if (methodCall->function->kind == SymbolKind::Class && structTypeNames.count(methodCall->function->className)) {
                return TypeInfo{ SymbolKind::Class, {}, 0, false, methodCall->function->className };
            }
            return methodCall->function->returnType;
        }
        if (methodCall->fieldCallee) return evaluateExprType(methodCall->fieldCallee.get()).typeParams[0];
        TypeInfo targetType = evaluateExprType(methodCall->target.get());
        if (isSimdType(targetType)) return simdMethodType(*methodCall, targetType);
        if (isSyncType(targetType)) {
            const std::string& mname = methodCall->method->ident;
            TypeInfo boolType{ SymbolKind::Int, {}, 0 };
            boolType.intBits = 1;
            boolType.isUnsigned = true;
            if (targetType.className == "atomic" && !targetType.typeParams.empty()) {
                if (mname == "compare_exchange") return boolType;
                if (mname != "store") return targetType.typeParams[0];
            }
            if (mname == "get" && !targetType.typeParams.empty()) return targetType.typeParams[0];
            if (mname.rfind("try_", 0) == 0 || mname == "wait_for" || mname == "cancelled"
                || (mname == "done" && targetType.className == "once")) {
                return boolType;
            }
            if (mname == "done") {
                TypeInfo ch{ SymbolKind::Channel, {}, 0 };
                ch.typeParams.push_back(boolType);
                return ch;
            }
            return TypeInfo{ SymbolKind::Int, {}, 0 };
        }
        // 容器方法返回类型：取元素的方法返回元素类型，keys 返回 vector<K>，其余为 int / bool
        if (isContainerType(targetType)) {
            static const std::set<std::string> elemMethods{
                "get", "pop", "front", "back", "pop_front", "pop_back", "recv" };
            const std::string& mname = methodCall->method->ident;
            if (mname == "span" && targetType.kind == SymbolKind::Vector) {
                TypeInfo sp{ SymbolKind::Span, {}, 0 };
                sp.typeParams.push_back(containerElemType(targetType));
                return sp;
            }
            if (elemMethods.count(mname)) return containerElemType(targetType);
            if (mname == "keys" && targetType.kind == SymbolKind::Map && !targetType.typeParams.empty()) {
                TypeInfo vec{ SymbolKind::Vector, {}, 0 };
                vec.typeParams.push_back(targetType.typeParams[0]);
                return vec;
            }
            TypeInfo result{ SymbolKind::Int, {}, 0 };
            if (mname == "contains" || mname == "closed" || mname == "empty") result.intBits = 1;
            return result;
        }
        if (targetType.kind == SymbolKind::Weak && !targetType.typeParams.empty()) return targetType.typeParams[0];
        if (targetType.kind == SymbolKind::String) {
            const std::string& mname = methodCall->method->ident;
            if (mname == "bytes") {
                TypeInfo byteTy{ SymbolKind::Int, {}, 0 };
                byteTy.intBits = 8;
                byteTy.isUnsigned = true;
                byteTy.isReadonly = true;
                TypeInfo sp{ SymbolKind::Span, {}, 0 };
                sp.typeParams.push_back(byteTy);
                return sp;
            }
            if (mname == "substr" || mname == "to_upper" || mname == "to_lower" || mname == "replace" || mname == "trim") {
                return TypeInfo{ SymbolKind::String, {}, 0, false };
            }
            TypeInfo result{ SymbolKind::Int, {}, 0 };
            if (mname == "contains") result.intBits = 1;
            if (mname == "split") {
                result.kind = SymbolKind::Vector;
                result.typeParams.push_back(TypeInfo{ SymbolKind::String, {}, 0 });
            }
            return result;
        }
        if (targetType.kind == SymbolKind::Array) {
            const std::string& mname = methodCall->method->ident;
            if (mname == "len") return TypeInfo{ SymbolKind::Int, {}, 0 };
            if (mname == "span") {
                TypeInfo sp{ SymbolKind::Span, {}, 0 };
                sp.typeParams.push_back(arrayElemType(targetType));
                return sp;
            }
        }
        if (isSpanType(targetType)) {
            const std::string& mname = methodCall->method->ident;
            if (mname == "span") return targetType;
            if (mname == "raw_ptr") {
                TypeInfo rp{ SymbolKind::RawPtr, {}, 0 };
                TypeInfo elem = spanElemType(targetType);
                elem.isReadonly = false;
                rp.typeParams.push_back(elem);
                return rp;
            }
            TypeInfo res{ SymbolKind::Int, {}, 0 };
            if (mname == "empty") { res.intBits = 1; res.isUnsigned = true; }
            if (mname == "fill" || mname == "copy_from" || mname.starts_with("write_")) {
                res.kind = SymbolKind::Invalid;
                res.isVoid = true;
            }
            if (mname.starts_with("read_") && mname.size() >= 7) {
                res.isUnsigned = mname[5] == 'u';
                res.intBits = std::stoi(mname.substr(6));
            }
            return res;
        }
        if (isRawPtrType(targetType)) {
            const std::string& mname = methodCall->method->ident;
            const TypeInfo elem = rawPtrElemType(targetType);
            if (mname == "addr") {
                TypeInfo u{ SymbolKind::Int, {}, 0 };
                u.intBits = 64;
                u.isUnsigned = true;
                return u;
            }
            if (mname == "offset" || mname == "add_bytes") return targetType;
            if (mname == "read" || mname == "volatile_read") return elem;
            if (mname == "write" || mname == "volatile_write") {
                TypeInfo v{ SymbolKind::Invalid, {}, 0 };
                v.isVoid = true;
                return v;
            }
            if (mname == "as_span") {
                TypeInfo sp{ SymbolKind::Span, {}, 0 };
                sp.typeParams.push_back(elem);
                return sp;
            }
            return TypeInfo{ SymbolKind::Int, {}, 0 };
        }
        auto retIt = classMethodReturnTypes.find(targetType.className);
        if (retIt != classMethodReturnTypes.end()) {
            auto mit = retIt->second.find(methodCall->method->ident);
            if (mit != retIt->second.end()) return mit->second;
        }
        return TypeInfo{ SymbolKind::Int, {}, 0 };
    }
    if (auto funcCall = dynamic_cast<const FuncCallExpr*>(expr)) {
        if (funcCall->addrOf) {
            TypeInfo rp{ SymbolKind::RawPtr, {}, 0 };
            TypeInfo elem = funcCall->args && funcCall->args->args.size() == 1 ? evaluateExprType(funcCall->args->args[0].get())
                                                                                : TypeInfo{ SymbolKind::Int, {}, 0 };
            elem.isConst = elem.isReadonly = false;
            rp.typeParams.push_back(elem);
            return rp;
        }
        if (SymbolInfo* sym = identSymbol(funcCall->name.get())) {
            if (sym->kind == SymbolKind::Function) return sym->returnType;
            if (sym->kind == SymbolKind::Enum) return typeInfoFromSymbol(sym);
            if (sym->kind == SymbolKind::Class && structTypeNames.count(sym->className)) {
                return TypeInfo{ SymbolKind::Class, {}, 0, false, sym->className };
            }
            TypeInfo callee = typeInfoFromSymbol(sym);
            if (isFuncValueType(callee) || isCFuncType(callee)) return callee.typeParams[0];
        }
    }
    return TypeInfo{ SymbolKind::Int, {}, 0 };
}

// ===== 容器运行时支持 =====

void ensureContainerRuntimeDeclared(CodeGenContext& ctx)
{
    declareRuntime(ctx);
}

uint64_t getTypeAllocSize(const TypeInfo& typeInfo, CodeGenContext& ctx)
{
    llvm::Type* ty = typeInfoToLLVMValueType(typeInfo, ctx.context);
    if (!ty) return 4; // fallback to i32
    return ctx.module.getDataLayout().getTypeAllocSize(ty);
}


TypeInfo containerElemType(const TypeInfo& container)
{
    size_t index = container.kind == SymbolKind::Map ? 1 : 0;
    return index < container.typeParams.size() ? container.typeParams[index] : TypeInfo{ SymbolKind::Int, {}, 0 };
}

TypeInfo containerKeyType(const TypeInfo& container)
{
    return container.typeParams.empty() ? TypeInfo{ SymbolKind::Int, {}, 0 } : container.typeParams[0];
}

TypeInfo subscriptElemType(const TypeInfo& base)
{
    if (isContainerType(base)) return containerElemType(base);
    if (isStringType(base)) {
        TypeInfo byte{ SymbolKind::Int, {}, 0 };
        byte.intBits = 8;
        byte.isUnsigned = true;
        return byte;
    }
    if (base.kind == SymbolKind::Array) return arrayElemType(base);
    if (isSpanType(base)) return spanElemType(base);
    if (isSimdType(base)) return simdElemType(base);
    TypeInfo elem{ base.isFloat ? SymbolKind::Float : SymbolKind::Int, {}, 0, base.isFloat };
    elem.intBits = base.intBits;
    elem.isUnsigned = base.isUnsigned;
    elem.floatBits = base.floatBits;
    if (base.kind == SymbolKind::Pointer && base.pointerLevel > 1) {
        elem.kind = SymbolKind::Pointer;
        elem.pointerLevel = base.pointerLevel - 1;
    }
    return elem;
}

FunctionScope::FunctionScope(CodeGenContext& ctx)
    : ctx(ctx)
    , saved(std::move(static_cast<FunctionState&>(ctx)))
    , savedIP(ctx.builder.saveIP())
    , savedFunction(ctx.currentFunction)
    , savedBlock(ctx.currentBlock)
{
    static_cast<FunctionState&>(ctx) = FunctionState{};
}

FunctionScope::~FunctionScope()
{
    static_cast<FunctionState&>(ctx) = std::move(saved);
    ctx.builder.restoreIP(savedIP);
    ctx.currentFunction = savedFunction;
    ctx.currentBlock = savedBlock;
}

static llvm::PointerType* ptrTy(CodeGenContext& ctx) { return llvm::PointerType::get(ctx.context, 0); }
static llvm::Type* voidTy(CodeGenContext& ctx) { return llvm::Type::getVoidTy(ctx.context); }
static llvm::Type* i32Ty(CodeGenContext& ctx) { return llvm::Type::getInt32Ty(ctx.context); }
static llvm::Type* i64Ty(CodeGenContext& ctx) { return llvm::Type::getInt64Ty(ctx.context); }

// 当前函数入口块的起始位置：此处的指令支配函数内的所有代码
static llvm::IRBuilder<> entryBuilder(CodeGenContext& ctx)
{
    llvm::BasicBlock& entry = ctx.builder.GetInsertBlock()->getParent()->getEntryBlock();
    return llvm::IRBuilder<>(&entry, entry.begin());
}

llvm::AllocaInst* createEntryAlloca(CodeGenContext& ctx, llvm::Type* type, const llvm::Twine& name)
{
    return entryBuilder(ctx).CreateAlloca(type, nullptr, name);
}

llvm::FunctionCallee runtimeFn(CodeGenContext& ctx, const std::string& name,
                               llvm::Type* ret, llvm::ArrayRef<llvm::Type*> args)
{
    return ctx.module.getOrInsertFunction(name, llvm::FunctionType::get(ret, args, false));
}

llvm::Type* returnLLVMType(const TypeInfo& type, CodeGenContext& ctx)
{
    if (type.isVoid && type.pointerLevel == 0) return voidTy(ctx);
    llvm::Type* ty = typeInfoToLLVMValueType(type, ctx.context);
    return ty ? ty : i32Ty(ctx);
}

std::map<const llvm::GlobalValue*, int> globalOwners;

int nextFileCounter(const std::string& kind, int fileId)
{
    static std::map<std::pair<std::string, int>, int> counters;
    return counters[{ kind, fileId }]++;
}

void emitFunctionBody(CodeGenContext& ctx, llvm::Function* function, const TypeInfo& returnType,
                      const std::function<void()>& body, const ASTNode* origin, const std::string& name,
                      bool coroutine)
{
    if (origin) globalOwners[function] = origin->fileId;
    FunctionScope scope(ctx);
    ctx.currentFunction = function;
    ctx.builder.SetInsertPoint(llvm::BasicBlock::Create(ctx.context, "entry", function));
    debugBeginFunction(ctx, function, origin, name);
    ctx.returnBlock = llvm::BasicBlock::Create(ctx.context, "return");
    ctx.returnType = returnType;
    llvm::Type* retTy = function->getReturnType();
    if (!retTy->isVoidTy()) {
        ctx.retAlloca = createEntryAlloca(ctx, retTy, "retval");
        ctx.builder.CreateStore(llvm::Constant::getNullValue(retTy), ctx.retAlloca);
    }

    if (coroutine) {
        // async：switch 型协程（LLVM 在 clang 的流水线里拆分）。帧用 malloc 分配；
        // 执行到末尾时释放帧并结束，不留最后的挂起点；每次挂起都回到调用方或恢复它的执行器
        auto& b = ctx.builder;
        function->addFnAttr(llvm::Attribute::PresplitCoroutine);
        llvm::Value* null = llvm::ConstantPointerNull::get(b.getPtrTy());
        ctx.coroId = b.CreateIntrinsic(llvm::Intrinsic::coro_id, {}, { b.getInt32(16), null, null, null }, {}, "coro.id");
        llvm::Value* size = b.CreateIntrinsic(llvm::Intrinsic::coro_size, { b.getInt64Ty() }, {}, {}, "coro.size");
        llvm::Value* mem = b.CreateCall(runtimeFn(ctx, "malloc", b.getPtrTy(), { b.getInt64Ty() }), { size }, "coro.mem");
        ctx.coroHandle = b.CreateIntrinsic(llvm::Intrinsic::coro_begin, {}, { ctx.coroId, mem }, {}, "coro.frame");
        ctx.coroExit = llvm::BasicBlock::Create(ctx.context, "coro.exit", function);
        ctx.coroDestroy = llvm::BasicBlock::Create(ctx.context, "coro.destroy", function);
    }
    ctx.pushCleanupScope();
    body();
    ctx.builder.CreateUnreachable(); // emitReturn 之后的块

    ctx.returnBlock->insertInto(function);
    ctx.builder.SetInsertPoint(ctx.returnBlock);
    if (coroutine) {
        auto& b = ctx.builder;
        b.CreateBr(ctx.coroDestroy);
        // 没有人销毁协程：只有执行到末尾时走这里
        b.SetInsertPoint(ctx.coroDestroy);
        llvm::Value* mem = b.CreateIntrinsic(llvm::Intrinsic::coro_free, {}, { ctx.coroId, ctx.coroHandle }, {}, "coro.free");
        b.CreateCall(runtimeFn(ctx, "free", b.getVoidTy(), { b.getPtrTy() }), { mem });
        b.CreateBr(ctx.coroExit);
        b.SetInsertPoint(ctx.coroExit);
        b.CreateIntrinsic(llvm::Intrinsic::coro_end, {}, { ctx.coroHandle, b.getFalse(), llvm::ConstantTokenNone::get(ctx.context) });
        b.CreateRetVoid();
    } else if (ctx.retAlloca) ctx.builder.CreateRet(ctx.builder.CreateLoad(retTy, ctx.retAlloca, "retval.load"));
    else ctx.builder.CreateRetVoid();
    debugEndFunction(ctx);
}

// ===== 类型分类 =====

bool isStringType(const TypeInfo& type)
{
    return type.kind == SymbolKind::String && type.pointerLevel == 0;
}

bool isContainerType(const TypeInfo& type)
{
    return type.pointerLevel == 0
        && (type.kind == SymbolKind::Vector || type.kind == SymbolKind::Map || type.kind == SymbolKind::Deque
            || type.kind == SymbolKind::Queue || type.kind == SymbolKind::Channel);
}

bool isClassValueType(const TypeInfo& type)
{
    return type.kind == SymbolKind::Class && type.pointerLevel == 0;
}

bool isObjectRefType(const TypeInfo& type)
{
    return type.kind == SymbolKind::Class && type.pointerLevel == 1;
}

bool isWeakType(const TypeInfo& type)
{
    return type.kind == SymbolKind::Weak;
}

bool isSyncType(const TypeInfo& type)
{
    return type.kind == SymbolKind::Sync && type.pointerLevel == 0;
}

// 声明时自动创建的引用类型：容器、channel 和同步类型
bool isAutoCreatedType(const TypeInfo& type)
{
    return isContainerType(type) || isSyncType(type);
}

bool isRefType(const TypeInfo& type)
{
    return isStringType(type) || isContainerType(type) || isObjectRefType(type) || isWeakType(type) || isSyncType(type);
}

static bool anyField(const std::string& className, const std::function<bool(const TypeInfo&)>& pred)
{
    auto it = classFieldLayouts.find(className);
    if (it == classFieldLayouts.end()) return false;
    return std::any_of(it->second.begin(), it->second.end(), [&](const auto& field) {
        return isClassValueType(field.second) ? anyField(field.second.className, pred) : pred(field.second);
    });
}

// 多返回值（按值存放的元组）的元素表；classFieldLayouts 中没有时按 typeParams 建立
static const std::vector<std::pair<std::string, TypeInfo>>& valueFields(const TypeInfo& type)
{
    auto it = classFieldLayouts.find(type.className);
    if (it != classFieldLayouts.end()) return it->second;
    auto& layout = classFieldLayouts[type.className];
    for (size_t i = 0; i < type.typeParams.size(); ++i) layout.emplace_back("$" + std::to_string(i), type.typeParams[i]);
    return layout;
}

bool ownsResource(const TypeInfo& type)
{
    if (isRefType(type) || isSpanType(type)) return true;
    if (type.kind == SymbolKind::Array && type.pointerLevel == 0) return ownsResource(arrayElemType(type));
    if (isTaggedEnumType(type)) {
        const auto& info = taggedEnumLayouts[type.className];
        for (const auto& v : info.variants) {
            for (const auto& [fn, ft] : v.fields) { (void)fn; if (ownsResource(ft)) return true; }
        }
        return false;
    }
    if (!isClassValueType(type)) return false;
    const auto& fields = valueFields(type);
    return std::any_of(fields.begin(), fields.end(), [](const auto& f) { return ownsResource(f.second); });
}

static CleanupKind ownedKind(const TypeInfo& type)
{
    return isRefType(type) ? CleanupKind::Ref : CleanupKind::Value;
}

// ===== 环分析 =====
// 只有可能经由强引用回到自身的类型才需要追踪函数；函数值可以捕获任何东西，视为可达一切

static std::vector<TypeInfo> strongEdges(const TypeInfo& type)
{
    std::vector<TypeInfo> out;
    if (isFuncValueType(type) || isWeakType(type) || isStringType(type)) return out;
    if (isContainerType(type)) return type.typeParams;
    if (isSyncType(type)) return type.className == "atomic" ? out : type.typeParams; // mutex<T>、rwlock<T> 持有 T
    if (type.kind == SymbolKind::Array) { out.push_back(arrayElemType(type)); return out; }
    if (isTaggedEnumType(type)) {
        for (const auto& v : taggedEnumLayouts[type.className].variants) {
            for (const auto& [fn, ft] : v.fields) { (void)fn; out.push_back(ft); }
        }
        return out;
    }
    if (type.kind != SymbolKind::Class) return out;
    if (isInterfaceType(type)) {
        for (const auto& [cls, ifaces] : classInterfaces) {
            if (std::find(ifaces.begin(), ifaces.end(), type.className) != ifaces.end()) {
                out.push_back(TypeInfo{ SymbolKind::Class, {}, 1, false, cls });
            }
        }
        return out;
    }
    for (const auto& [name, field] : valueFields(type)) out.push_back(field);
    if (type.pointerLevel == 1) {
        auto children = classChildren.find(type.className);
        if (children != classChildren.end()) {
            for (const auto& child : children->second) out.push_back(TypeInfo{ SymbolKind::Class, {}, 1, false, child });
        }
    }
    return out;
}

bool mayCycle(const TypeInfo& type)
{
    if (isFuncValueType(type)) return true;
    if (type.kind == SymbolKind::Array) return mayCycle(arrayElemType(type));
    if (!isContainerType(type) && !isSyncType(type) && type.kind != SymbolKind::Class && !isTaggedEnumType(type)) return false;
    static std::unordered_map<std::string, bool> memo;
    const std::string key = describeType(type);
    if (auto it = memo.find(key); it != memo.end()) return it->second;
    std::set<std::string> seen;
    std::vector<TypeInfo> work = strongEdges(type);
    bool result = false;
    while (!work.empty() && !result) {
        TypeInfo next = work.back();
        work.pop_back();
        if (isFuncValueType(next)) { result = true; break; }
        const std::string nextKey = describeType(next);
        if (nextKey == key) { result = true; break; }
        if (!seen.insert(nextKey).second) continue;
        for (auto& edge : strongEdges(next)) work.push_back(std::move(edge));
    }
    return memo[key] = result;
}

// ===== 类型描述符 =====

llvm::StructType* vlangTypeStruct(CodeGenContext& ctx)
{
    if (auto* ty = llvm::StructType::getTypeByName(ctx.context, "__VlangType")) return ty;
    auto* p = ptrTy(ctx);
    return llvm::StructType::create(ctx.context, {
        i32Ty(ctx), i32Ty(ctx), i64Ty(ctx), i64Ty(ctx), p, p, p, p, p, p, p, llvm::ArrayType::get(p, 4) }, "__VlangType");
}

static llvm::GlobalVariable* externType(CodeGenContext& ctx, const std::string& name)
{
    if (auto* g = ctx.module.getNamedGlobal(name)) return g;
    return new llvm::GlobalVariable(ctx.module, vlangTypeStruct(ctx), true, llvm::GlobalValue::ExternalLinkage, nullptr, name);
}

static llvm::Constant* cString(CodeGenContext& ctx, const std::string& text)
{
    return ctx.builder.CreateGlobalString(text, ".str", 0, &ctx.module);
}

static llvm::Constant* makeTypeDescriptor(CodeGenContext& ctx, const std::string& globalName, uint32_t kind, uint64_t size,
                                          llvm::Constant* drop, llvm::Constant* copy, llvm::Constant* trace,
                                          const std::string& typeName, llvm::Constant* reflect = nullptr,
                                          llvm::Constant* methods = nullptr, llvm::Constant* base = nullptr,
                                          llvm::Constant* interfaces = nullptr)
{
    auto* p = ptrTy(ctx);
    auto* null = llvm::ConstantPointerNull::get(p);
    auto orNull = [&](llvm::Constant* c) { return c ? c : static_cast<llvm::Constant*>(null); };
    auto* ty = vlangTypeStruct(ctx);
    auto* init = llvm::ConstantStruct::get(ty, {
        ctx.builder.getInt32(1), ctx.builder.getInt32(kind), ctx.builder.getInt64(size), ctx.builder.getInt64(8),
        orNull(drop), orNull(copy), orNull(trace), cString(ctx, typeName), orNull(reflect), orNull(methods), orNull(base),
        llvm::ConstantArray::get(llvm::ArrayType::get(p, 4), { orNull(interfaces), null, null, null }) });
    auto* global = ctx.module.getNamedGlobal(globalName);
    if (!global) {
        global = new llvm::GlobalVariable(ctx.module, ty, true, llvm::GlobalValue::InternalLinkage, nullptr, globalName);
    }
    global->setInitializer(init);
    return global;
}

// ===== 类字段操作 =====
// 每个类（及元组）按需生成内部函数，逐字段处理其持有的引用

enum class FieldOp {
    Init,   // 创建容器字段
    Drop,   // 释放引用字段并清零
    Copy,   // 按位复制之后：为引用字段增加计数
    Trace,  // 环回收：访问可能成环的引用字段
};

static bool fieldNeeded(FieldOp op, const TypeInfo& type)
{
    switch (op) {
    case FieldOp::Init: return isAutoCreatedType(type);
    case FieldOp::Drop: case FieldOp::Copy: return isRefType(type);
    case FieldOp::Trace: return isRefType(type) && !isWeakType(type) && mayCycle(type);
    }
    return false;
}

static bool anyValueField(const TypeInfo& type, FieldOp op)
{
    if (type.kind == SymbolKind::Array && type.pointerLevel == 0) {
        const TypeInfo elem = arrayElemType(type);
        return isValueAggregate(elem) ? anyValueField(elem, op) : fieldNeeded(op, elem);
    }
    if (isTaggedEnumType(type)) {
        if (op == FieldOp::Init) return false; // 枚举零值是 tag=0，不自动创建容器
        for (const auto& v : taggedEnumLayouts[type.className].variants) {
            for (const auto& [fn, ft] : v.fields) {
                (void)fn;
                if (isValueAggregate(ft) ? anyValueField(ft, op) : fieldNeeded(op, ft)) return true;
            }
        }
        return false;
    }
    for (const auto& [name, field] : valueFields(type)) {
        if (isValueAggregate(field) ? anyValueField(field, op) : fieldNeeded(op, field)) return true;
    }
    return false;
}

// 字段函数：Init / Drop / Copy 为 void(ptr)，Trace 为 void(ptr, visit, ctx)
// type 按值传递：实参可能来自 ctx.returnType，进入 FunctionScope 后会被移走
static llvm::Function* getFieldFn(CodeGenContext& ctx, const TypeInfo type, FieldOp op)
{
    static const char* const prefixes[] = { "__vlang_init.", "__vlang_fields_drop.", "__vlang_copy.", "__vlang_trace." };
    if (!anyValueField(type, op)) return nullptr;
    const std::string keyName = type.kind == SymbolKind::Array ? describeType(type) : type.className;
    std::string name = prefixes[static_cast<int>(op)] + keyName;
    if (auto* existing = ctx.module.getFunction(name)) return existing;

    std::vector<llvm::Type*> params{ ptrTy(ctx) };
    if (op == FieldOp::Trace) params = { ptrTy(ctx), ptrTy(ctx), ptrTy(ctx) };
    auto* fn = llvm::Function::Create(llvm::FunctionType::get(voidTy(ctx), params, false),
                                      llvm::Function::InternalLinkage, name, ctx.module);
    llvm::Value* obj = fn->getArg(0);

    FunctionScope scope(ctx);
    ctx.currentFunction = fn;
    auto& b = ctx.builder;
    b.SetInsertPoint(llvm::BasicBlock::Create(ctx.context, "entry", fn));

    auto emitElemOp = [&](llvm::Value* addr, const TypeInfo& field) {
        if (isValueAggregate(field)) {
            if (auto* nested = getFieldFn(ctx, field, op)) {
                std::vector<llvm::Value*> args{ addr };
                if (op == FieldOp::Trace) { args.push_back(fn->getArg(1)); args.push_back(fn->getArg(2)); }
                b.CreateCall(nested, args);
            }
            return;
        }
        if (!fieldNeeded(op, field)) return;
        if (op == FieldOp::Init) {
            b.CreateStore(createContainer(field, ctx), addr);
            return;
        }
        llvm::Value* ref = b.CreateLoad(ptrTy(ctx), addr);
        if (op == FieldOp::Drop) {
            b.CreateStore(llvm::ConstantPointerNull::get(ptrTy(ctx)), addr);
            b.CreateCall(runtimeFn(ctx, "vlang_release", voidTy(ctx), { ptrTy(ctx) }), { ref });
        } else if (op == FieldOp::Copy) {
            b.CreateCall(runtimeFn(ctx, "vlang_retain", voidTy(ctx), { ptrTy(ctx) }), { ref });
        } else {
            auto* visitBB = llvm::BasicBlock::Create(ctx.context, "visit", fn);
            auto* nextBB = llvm::BasicBlock::Create(ctx.context, "next", fn);
            b.CreateCondBr(b.CreateIsNull(ref), nextBB, visitBB);
            b.SetInsertPoint(visitBB);
            b.CreateCall(llvm::FunctionType::get(voidTy(ctx), { ptrTy(ctx), ptrTy(ctx) }, false), fn->getArg(1),
                         { ref, fn->getArg(2) });
            b.CreateBr(nextBB);
            b.SetInsertPoint(nextBB);
        }
    };

    if (type.kind == SymbolKind::Array && type.pointerLevel == 0) {
        uint64_t total = 1;
        for (int d : type.dims) total *= static_cast<uint64_t>(d);
        const TypeInfo elem = arrayElemType(type);
        llvm::Type* elemTy = typeInfoToLLVMValueType(elem, ctx.context);
        llvm::AllocaInst* idxSlot = createEntryAlloca(ctx, i64Ty(ctx), "arr.i");
        b.CreateStore(b.getInt64(0), idxSlot);
        auto* condBB = llvm::BasicBlock::Create(ctx.context, "arr.cond", fn);
        auto* bodyBB = llvm::BasicBlock::Create(ctx.context, "arr.body", fn);
        auto* doneBB = llvm::BasicBlock::Create(ctx.context, "arr.done", fn);
        b.CreateBr(condBB);
        b.SetInsertPoint(condBB);
        llvm::Value* idx = b.CreateLoad(i64Ty(ctx), idxSlot, "i");
        b.CreateCondBr(b.CreateICmpULT(idx, b.getInt64(total)), bodyBB, doneBB);
        b.SetInsertPoint(bodyBB);
        llvm::Value* elemAddr = b.CreateGEP(elemTy, obj, { idx }, "elem");
        emitElemOp(elemAddr, elem);
        b.CreateStore(b.CreateAdd(idx, b.getInt64(1)), idxSlot);
        b.CreateBr(condBB);
        b.SetInsertPoint(doneBB);
        b.CreateRetVoid();
        return fn;
    }

    if (isTaggedEnumType(type)) {
        llvm::StructType* enumTy = getTaggedEnumStructType(type.className, ctx.context);
        llvm::Value* tagPtr = b.CreateStructGEP(enumTy, obj, 0, "enum.tag.ptr");
        llvm::Value* tag = b.CreateLoad(i32Ty(ctx), tagPtr, "enum.tag");
        llvm::Value* payloadPtr = b.CreateStructGEP(enumTy, obj, 1, "enum.payload");
        auto* doneBB = llvm::BasicBlock::Create(ctx.context, "enum.op.done", fn);
        const auto& info = taggedEnumLayouts[type.className];
        llvm::SwitchInst* sw = b.CreateSwitch(tag, doneBB, static_cast<unsigned>(info.variants.size()));
        for (const auto& v : info.variants) {
            if (!v.payloadStructTy) continue;
            bool variantNeeds = false;
            for (const auto& [fnName, ft] : v.fields) {
                (void)fnName;
                if (isValueAggregate(ft) ? anyValueField(ft, op) : fieldNeeded(op, ft)) { variantNeeds = true; break; }
            }
            if (!variantNeeds) continue;
            auto* vBB = llvm::BasicBlock::Create(ctx.context, "enum.v." + v.name, fn);
            sw->addCase(b.getInt32(v.tag), vBB);
            b.SetInsertPoint(vBB);
            for (size_t i = 0; i < v.fields.size(); ++i) {
                llvm::Value* faddr = b.CreateStructGEP(v.payloadStructTy, payloadPtr, static_cast<unsigned>(i), v.fields[i].first);
                emitElemOp(faddr, v.fields[i].second);
            }
            b.CreateBr(doneBB);
        }
        b.SetInsertPoint(doneBB);
        b.CreateRetVoid();
        return fn;
    }

    llvm::StructType* layoutTy = classStruct(type, ctx.context);
    const auto fields = valueFields(type);
    for (size_t i = 0; i < fields.size(); ++i) {
        llvm::Value* addr = b.CreateStructGEP(layoutTy, obj, static_cast<unsigned>(i), fields[i].first);
        emitElemOp(addr, fields[i].second);
    }
    b.CreateRetVoid();
    return fn;
}

static void callFieldFn(CodeGenContext& ctx, const TypeInfo& type, FieldOp op, llvm::Value* addr)
{
    if (auto* fn = getFieldFn(ctx, type, op)) ctx.builder.CreateCall(fn, { addr });
}

static TypeInfo objectType(const std::string& className)
{
    return TypeInfo{ SymbolKind::Class, {}, 1, false, className };
}

void emitInitHeapFields(llvm::Value* obj, const std::string& className, CodeGenContext& ctx)
{
    callFieldFn(ctx, objectType(className), FieldOp::Init, obj);
}

// 对象的 drop：析构函数由子类到父类依次执行，之后释放字段
static llvm::Constant* classDropFn(const std::string& className, CodeGenContext& ctx)
{
    std::vector<llvm::Function*> dtors;
    for (std::string name = className;;) {
        if (auto* dtor = ctx.module.getFunction(buildDtorName(name))) dtors.push_back(dtor);
        auto base = classBases.find(name);
        if (base == classBases.end()) break;
        name = base->second;
    }
    llvm::Function* drop = getFieldFn(ctx, objectType(className), FieldOp::Drop);
    if (dtors.empty()) return drop;
    if (dtors.size() == 1 && !drop) return dtors[0];

    std::string name = "__vlang_drop." + className;
    if (auto* existing = ctx.module.getFunction(name)) return existing;
    auto* fn = llvm::Function::Create(llvm::FunctionType::get(voidTy(ctx), { ptrTy(ctx) }, false),
                                      llvm::Function::InternalLinkage, name, ctx.module);
    FunctionScope scope(ctx);
    ctx.currentFunction = fn;
    ctx.builder.SetInsertPoint(llvm::BasicBlock::Create(ctx.context, "entry", fn));
    for (auto* dtor : dtors) ctx.builder.CreateCall(dtor, { fn->getArg(0) });
    if (drop) ctx.builder.CreateCall(drop, { fn->getArg(0) });
    ctx.builder.CreateRetVoid();
    return fn;
}

// ===== 类型描述符与虚表 =====
// 每个类一个 VlangType：drop、trace、反射信息、方法表（槽位 i = classMethodNames 的第 i 个方法）与父类

bool isPolymorphic(const std::string& className)
{
    return classBases.count(className) || classChildren.count(className);
}

std::string ctorOwner(const std::string& className, size_t paramCount)
{
    const auto& arities = classCtorArities[className];
    if (std::find(arities.begin(), arities.end(), paramCount) != arities.end()) return className;
    auto base = classBases.find(className);
    return arities.empty() && base != classBases.end() ? ctorOwner(base->second, paramCount) : std::string();
}

llvm::StructType* classInfoType(CodeGenContext& ctx)
{
    auto* i32 = i32Ty(ctx);
    return llvm::StructType::get(ctx.context, { ptrTy(ctx), i32, ptrTy(ctx), i32, ptrTy(ctx) });
}

// 接口的标识：每个接口一个全局常量，以地址区分（同名接口在不同模块中名称不同）
llvm::Constant* interfaceId(const std::string& iface, CodeGenContext& ctx)
{
    const std::string name = "__vlang_iface." + iface;
    if (auto* existing = ctx.module.getNamedGlobal(name)) return existing;
    auto* init = llvm::ConstantDataArray::getString(ctx.context, iface);
    return new llvm::GlobalVariable(ctx.module, init->getType(), true, llvm::GlobalValue::InternalLinkage, init, name);
}

// 类实现的接口表：{ 接口标识, 方法表 } 数组，以空标识结尾；按接口方法的声明顺序排列实现
static llvm::Constant* interfaceTable(const std::string& className, CodeGenContext& ctx)
{
    const std::vector<std::string> ifaces = allInterfaces(className);
    if (ifaces.empty()) return nullptr;
    auto* p = ptrTy(ctx);
    auto* null = llvm::ConstantPointerNull::get(p);
    auto* entryTy = llvm::StructType::get(ctx.context, { p, p });
    std::vector<llvm::Constant*> entries;
    for (const auto& iface : ifaces) {
        std::vector<llvm::Constant*> slots;
        for (const auto& m : interfaceMethods[iface]) {
            auto* fn = ctx.module.getFunction(classMethodImpls[className][m.name]);
            slots.push_back(fn ? static_cast<llvm::Constant*>(fn) : null);
        }
        llvm::Constant* methods = null;
        if (!slots.empty()) {
            auto* type = llvm::ArrayType::get(p, slots.size());
            methods = new llvm::GlobalVariable(ctx.module, type, true, llvm::GlobalValue::PrivateLinkage,
                                               llvm::ConstantArray::get(type, slots), "__vlang_imethods." + className + "." + iface);
        }
        entries.push_back(llvm::ConstantStruct::get(entryTy, { interfaceId(iface, ctx), methods }));
    }
    entries.push_back(llvm::ConstantStruct::get(entryTy, { null, null }));
    auto* type = llvm::ArrayType::get(entryTy, entries.size());
    return new llvm::GlobalVariable(ctx.module, type, true, llvm::GlobalValue::PrivateLinkage,
                                    llvm::ConstantArray::get(type, entries), "__vlang_itable." + className);
}

llvm::Constant* getClassType(const std::string& className, CodeGenContext& ctx)
{
    const std::string name = "__vlang_type." + className;
    if (auto* existing = ctx.module.getNamedGlobal(name)) return existing;
    // 先建立空的全局变量：drop / trace 与父类描述符可能引用它
    auto* global = new llvm::GlobalVariable(ctx.module, vlangTypeStruct(ctx), true,
                                            llvm::GlobalValue::InternalLinkage, nullptr, name);
    auto* null = llvm::ConstantPointerNull::get(ptrTy(ctx));
    auto table = [&](const std::string& tableName) -> llvm::Constant* {
        auto* g = ctx.module.getNamedGlobal(tableName);
        return g ? static_cast<llvm::Constant*>(g) : null;
    };
    const auto& methods = classMethodNames[className];
    auto* info = llvm::ConstantStruct::get(classInfoType(ctx), {
        stringLiteral(className, ctx),
        ctx.builder.getInt32(static_cast<uint32_t>(classFieldLayouts[className].size())),
        table("__vlang_reflect_fields_" + className),
        ctx.builder.getInt32(static_cast<uint32_t>(methods.size())),
        table("__vlang_reflect_methods_" + className) });
    auto* infoGlobal = new llvm::GlobalVariable(ctx.module, info->getType(), true, llvm::GlobalValue::PrivateLinkage,
                                                info, "__vlang_class_info." + className);
    llvm::Constant* methodTable = null;
    if (!methods.empty()) {
        std::vector<llvm::Constant*> slots;
        for (const auto& method : methods) {
            auto* fn = ctx.module.getFunction(classMethodImpls[className][method]);
            slots.push_back(fn ? static_cast<llvm::Constant*>(fn) : null);
        }
        auto* type = llvm::ArrayType::get(ptrTy(ctx), slots.size());
        methodTable = new llvm::GlobalVariable(ctx.module, type, true, llvm::GlobalValue::PrivateLinkage,
                                               llvm::ConstantArray::get(type, slots), "__vlang_methods." + className);
    }
    auto base = classBases.find(className);
    llvm::Constant* baseType = base == classBases.end() ? nullptr : getClassType(base->second, ctx);
    const TypeInfo self = objectType(className);
    llvm::Constant* trace = mayCycle(self) ? getFieldFn(ctx, self, FieldOp::Trace) : nullptr;
    llvm::StructType* layout = classStructTypes[className];
    uint64_t size = layout && !layout->isOpaque() ? ctx.module.getDataLayout().getTypeAllocSize(layout) : 0;
    const bool isClosure = className.starts_with("__closure.");
    makeTypeDescriptor(ctx, name, isClosure ? 4 : 3, size, classDropFn(className, ctx), nullptr, trace, className,
                       infoGlobal, methodTable, baseType, interfaceTable(className, ctx));
    return global;
}

// 对象的类型描述符（位于引用之前 8 字节）
llvm::Value* emitObjectType(llvm::Value* obj, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    return b.CreateLoad(ptrTy(ctx), b.CreateConstGEP1_64(b.getInt8Ty(), obj, -8), "obj.type");
}

llvm::Value* emitVTable(llvm::Value* obj, const std::string& staticClass, bool checkNil, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    auto load = [&] {
        llvm::Value* type = emitObjectType(obj, ctx);
        return b.CreateLoad(ptrTy(ctx), b.CreateConstGEP1_64(b.getInt8Ty(), type, 64), "methods");
    };
    if (!checkNil) return load();
    llvm::BasicBlock* entry = b.GetInsertBlock();
    llvm::Value* staticMethods = b.CreateLoad(ptrTy(ctx), b.CreateConstGEP1_64(b.getInt8Ty(), getClassType(staticClass, ctx), 64));
    auto* loadBB = llvm::BasicBlock::Create(ctx.context, "vtable.load", entry->getParent());
    auto* doneBB = llvm::BasicBlock::Create(ctx.context, "vtable.done", entry->getParent());
    b.CreateCondBr(b.CreateIsNull(obj), doneBB, loadBB);
    b.SetInsertPoint(loadBB);
    llvm::Value* loaded = load();
    loadBB = b.GetInsertBlock();
    b.CreateBr(doneBB);
    b.SetInsertPoint(doneBB);
    auto* result = b.CreatePHI(ptrTy(ctx), 2, "vtable");
    result->addIncoming(staticMethods, entry);
    result->addIncoming(loaded, loadBB);
    return result;
}

// 访问对象成员之前：引用为 nil 时以源码位置报错
void emitNilCheck(llvm::Value* obj, const ASTNode& node, CodeGenContext& ctx, const char* what)
{
    if (llvm::isa<llvm::AllocaInst>(obj)) return;
    auto& b = ctx.builder;
    llvm::Function* fn = b.GetInsertBlock()->getParent();
    auto* nilBB = llvm::BasicBlock::Create(ctx.context, "nil", fn);
    auto* okBB = llvm::BasicBlock::Create(ctx.context, "nonnil", fn);
    b.CreateCondBr(b.CreateIsNull(obj), nilBB, okBB,
                   llvm::MDBuilder(ctx.context).createBranchWeights(1, 1 << 20));
    b.SetInsertPoint(nilBB);
    std::string where = sourceFileName(node.fileId) + ":" + std::to_string(node.lineno) + ":" + std::to_string(node.column);
    b.CreateCall(runtimeFn(ctx, "vlang_panic", voidTy(ctx), { ptrTy(ctx) }),
                 { cString(ctx, where + (what ? what : ": 访问了 nil 对象的成员")) });
    b.CreateUnreachable();
    b.SetInsertPoint(okBB);
}

// ===== 容器元素描述符 =====

llvm::Constant* elemDescriptor(const TypeInfo& type, CodeGenContext& ctx)
{
    if (isStringType(type)) return externType(ctx, "vlang_type_string_ref");
    if (isRefType(type)) {
        return externType(ctx, !isWeakType(type) && mayCycle(type) ? "vlang_type_ref" : "vlang_type_ref_acyclic");
    }
    const uint64_t size = getTypeAllocSize(type, ctx);
    if (isValueAggregate(type) && ownsResource(type)) {
        const std::string keyName = type.kind == SymbolKind::Array ? describeType(type) : type.className;
        const std::string name = "__vlang_valtype." + keyName;
        if (auto* existing = ctx.module.getNamedGlobal(name)) return existing;
        auto* global = new llvm::GlobalVariable(ctx.module, vlangTypeStruct(ctx), true,
                                                llvm::GlobalValue::InternalLinkage, nullptr, name);
        auto* drop = getFieldFn(ctx, type, FieldOp::Drop);
        // copy(dst, src)：按位复制后增加引用计数
        auto* copy = llvm::Function::Create(llvm::FunctionType::get(voidTy(ctx), { ptrTy(ctx), ptrTy(ctx) }, false),
                                            llvm::Function::InternalLinkage, "__vlang_valcopy." + keyName, ctx.module);
        {
            FunctionScope scope(ctx);
            ctx.currentFunction = copy;
            ctx.builder.SetInsertPoint(llvm::BasicBlock::Create(ctx.context, "entry", copy));
            ctx.builder.CreateMemCpy(copy->getArg(0), llvm::MaybeAlign(), copy->getArg(1), llvm::MaybeAlign(), size);
            callFieldFn(ctx, type, FieldOp::Copy, copy->getArg(0));
            ctx.builder.CreateRetVoid();
        }
        llvm::Constant* trace = mayCycle(type) ? getFieldFn(ctx, type, FieldOp::Trace) : nullptr;
        makeTypeDescriptor(ctx, name, 12, size, drop, copy, trace, describeType(type));
        return global;
    }
    if (size == 1 || size == 2 || size == 4 || size == 8) return externType(ctx, "vlang_type_plain" + std::to_string(size));
    const std::string name = "__vlang_plain." + std::to_string(size);
    if (auto* existing = ctx.module.getNamedGlobal(name)) return existing;
    return makeTypeDescriptor(ctx, name, 0, size, nullptr, nullptr, nullptr, "plain");
}

// ===== RAII 清理实现 =====

// 释放 addr 处的拥有型值（不修改该地址）
static void emitDrop(llvm::Value* addr, CleanupKind kind, const TypeInfo* valueType, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    if (kind == CleanupKind::Ref) {
        b.CreateCall(runtimeFn(ctx, "vlang_release", voidTy(ctx), { ptrTy(ctx) }), { b.CreateLoad(ptrTy(ctx), addr, "drop") });
    } else if (kind == CleanupKind::Value && valueType && isSpanType(*valueType)) {
        llvm::Value* ownerPtr = b.CreateStructGEP(vlangSpanType(ctx.context), addr, 2, "span.owner.ptr");
        llvm::Value* owner = b.CreateLoad(ptrTy(ctx), ownerPtr, "span.owner");
        b.CreateCall(runtimeFn(ctx, "vlang_release", voidTy(ctx), { ptrTy(ctx) }), { owner });
    } else if (kind == CleanupKind::Value && valueType) {
        callFieldFn(ctx, *valueType, FieldOp::Drop, addr);
    }
}

void emitCleanupForEntry(CodeGenContext& ctx, const CleanupEntry& entry)
{
    if (entry.kind == CleanupKind::Defer) {
        entry.deferred->run(ctx);
        return;
    }
    emitDrop(entry.addr, entry.kind, &entry.type, ctx);
}

void emitScopeCleanup(CodeGenContext& ctx)
{
    if (ctx.cleanupStack.empty()) return;
    emitCleanupDownTo(ctx, ctx.cleanupStack.size() - 1);
    ctx.popCleanupScope();
}

void emitCleanupDownTo(CodeGenContext& ctx, size_t depth)
{
    for (size_t i = ctx.cleanupStack.size(); i > depth; --i) {
        const auto entries = ctx.cleanupStack[i - 1]; // 副本：defer 的语句体会使用清理栈
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            emitCleanupForEntry(ctx, *it);
        }
    }
}

void emitDefers(CodeGenContext& ctx)
{
    const auto entries = ctx.cleanupStack.back();
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
        if (it->kind == CleanupKind::Defer) emitCleanupForEntry(ctx, *it);
    }
    std::erase_if(ctx.cleanupStack.back(), [](const auto& entry) { return entry.kind == CleanupKind::Defer; });
}

static bool hasPendingDefer(const CodeGenContext& ctx)
{
    return std::any_of(ctx.cleanupStack.begin(), ctx.cleanupStack.end(), [](const auto& scope) {
        return std::any_of(scope.begin(), scope.end(), [](const auto& e) { return e.kind == CleanupKind::Defer; });
    });
}

// ===== 所有权 =====

llvm::Value* trackOwned(llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx)
{
    if (!val || !ownsResource(type) || llvm::isa<llvm::ConstantPointerNull>(val)) return val;
    auto entry = entryBuilder(ctx);
    llvm::AllocaInst* slot = entry.CreateAlloca(val->getType(), nullptr, "tmp.owned");
    // 临时值可能产生于条件分支（&& / ||），入口处清零使无条件释放是安全的
    entry.CreateStore(llvm::Constant::getNullValue(val->getType()), slot);
    ctx.builder.CreateStore(val, slot);
    ctx.ownedTemps.push_back({ val, { slot, ownedKind(type), type } });
    return val;
}

bool isOwnedTemp(llvm::Value* val, CodeGenContext& ctx)
{
    return std::any_of(ctx.ownedTemps.begin(), ctx.ownedTemps.end(), [&](const auto& t) { return t.first == val; });
}

llvm::Value* takeOwned(llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx)
{
    if (!val || !ownsResource(type)) return val;
    for (auto it = ctx.ownedTemps.begin(); it != ctx.ownedTemps.end(); ++it) {
        if (it->first != val) continue;
        ctx.builder.CreateStore(llvm::Constant::getNullValue(val->getType()), it->second.slot);
        ctx.ownedTemps.erase(it);
        return val;
    }
    if (llvm::isa<llvm::Constant>(val) && isRefType(type)) return val; // nil 与不朽的字面量
    if (isRefType(type)) {
        ctx.builder.CreateCall(runtimeFn(ctx, "vlang_retain", voidTy(ctx), { ptrTy(ctx) }), { val });
        return val;
    }
    if (isSpanType(type)) {
        llvm::Value* owner = ctx.builder.CreateExtractValue(val, 2, "span.owner");
        ctx.builder.CreateCall(runtimeFn(ctx, "vlang_retain", voidTy(ctx), { ptrTy(ctx) }), { owner });
        return val;
    }
    llvm::AllocaInst* tmp = createEntryAlloca(ctx, val->getType(), "tmp.copy");
    ctx.builder.CreateStore(val, tmp);
    callFieldFn(ctx, type, FieldOp::Copy, tmp);
    return ctx.builder.CreateLoad(val->getType(), tmp);
}

void flushTemps(CodeGenContext& ctx)
{
    for (auto& [val, temp] : ctx.ownedTemps) {
        emitDrop(temp.slot, temp.kind, &temp.type, ctx);
        ctx.builder.CreateStore(llvm::Constant::getNullValue(temp.slot->getAllocatedType()), temp.slot);
    }
    ctx.ownedTemps.clear();
}

bool mayRunCode(const Expr* expr)
{
    if (auto* ref = dynamic_cast<const ExprRef*>(expr)) return mayRunCode(ref->target);
    if (auto* b = dynamic_cast<const BinaryExpr*>(expr); b && b->overload) return true;
    if (auto* u = dynamic_cast<const UnaryExpr*>(expr); u && u->overload) return true;
    if (auto* a = dynamic_cast<const ArraySubscriptExpr*>(expr); a && a->overload) return true;
    if (!expr || dynamic_cast<const NumberExpr*>(expr) || dynamic_cast<const FloatNumberExpr*>(expr)
        || dynamic_cast<const NilExpr*>(expr) || dynamic_cast<const StringLiteralExpr*>(expr)) return false;
    if (auto* e = dynamic_cast<const IdentExpr*>(expr)) {
        (void)e;
        return false;
    }
    if (auto* e = dynamic_cast<const MemberAccessExpr*>(expr)) {
        return e->symbol && e->symbol->kind == SymbolKind::Function ? false : mayRunCode(e->target.get());
    }
    if (auto* e = dynamic_cast<const BoolExpr*>(expr)) {
        return mayRunCode(e->lhs.get()) || mayRunCode(e->rhs.get())
            || mayRunCode(e->bool_lhs.get()) || mayRunCode(e->bool_rhs.get());
    }
    if (auto* e = dynamic_cast<const BinaryExpr*>(expr)) return mayRunCode(e->lhs.get()) || mayRunCode(e->rhs.get());
    if (auto* e = dynamic_cast<const UnaryExpr*>(expr)) return mayRunCode(e->rhs.get());
    if (auto* e = dynamic_cast<const FormatExpr*>(expr)) {
        return std::any_of(e->parts.begin(), e->parts.end(), [](const auto& p) { return mayRunCode(p.value.get()); });
    }
    if (auto* e = dynamic_cast<const ArraySubscriptExpr*>(expr)) {
        return mayRunCode(e->array.get()) || std::any_of(e->subscript.begin(), e->subscript.end(), [](const auto& i) { return mayRunCode(i.get()); });
    }
    return true;
}

// 借用的值是否不会被其他代码释放：字面量，或未逃逸的局部变量 / 形参
static bool isStableOwner(const Expr* expr)
{
    if (auto* ref = dynamic_cast<const ExprRef*>(expr)) return isStableOwner(ref->target);
    if (dynamic_cast<const StringLiteralExpr*>(expr) || dynamic_cast<const NilExpr*>(expr)) return true;
    if (auto* ident = dynamic_cast<const IdentExpr*>(expr)) {
        SymbolInfo* symbol = identSymbol(ident);
        return symbol && !symbol->escapes && !symbol->owner;
    }
    return false;
}

// ===== 借用分析：不改写已有对象的函数 =====
//
// 函数 f 若满足以下各条，执行期间就不会让调用方已有的任何对象失去引用：不给字段、元素、全局变量
// 或捕获的变量赋值；不调用可能改写容器的内置方法；不 new（构造函数可执行任意代码）、不建闭包、
// 不调用函数值、方法、extern 函数，也不 spawn；只调用满足同样条件的函数。没有对象失去引用，
// 也就没有析构函数会运行。不认识的语法一律视为不满足，因此分析只会偏保守。
namespace {

struct KeepsObjects {
    std::set<const SymbolInfo*> locals;   // 函数自己的形参与局部变量
    std::vector<const Func*> tentative;   // 在“正在分析的函数都满足”这一假设下得出满足的函数

    bool readOnlyMethod(const std::string& name)
    {
        static const std::set<std::string> names = {
            "len", "size", "empty", "is_empty", "contains", "find", "index_of", "starts_with", "ends_with",
            "substr", "to_lower", "to_upper", "trim", "get", "at", "first", "last", "keys", "values",
        };
        return names.count(name) > 0;
    }

    bool args(const ArgList* list)
    {
        if (!list) return true;
        for (const auto& a : list->args) {
            if (!expr(a.get())) return false;
            TypeInfo t = evaluateExprType(a.get());
            if (isFuncValueType(t) || isCFuncType(t)) return false;   // 内置函数可能调用它
        }
        return true;
    }

    bool callee(const SymbolInfo* fn, const ArgList* list)
    {
        if (!fn || fn->kind != SymbolKind::Function || fn->isExtern) return false;
        if (!args(list)) return false;
        if (fn->isBuiltin) return true;
        return fn->funcDef && func(*fn->funcDef);
    }

    bool printable(const Expr* e)
    {
        if (!expr(e)) return false;
        return evaluateExprType(e).kind != SymbolKind::Class;   // 打印对象会调用它的方法
    }

    bool expr(const Expr* e)
    {
        if (!e) return true;
        if (auto* r = dynamic_cast<const ExprRef*>(e)) return expr(r->target);
        if (dynamic_cast<const NumberExpr*>(e) || dynamic_cast<const FloatNumberExpr*>(e)
            || dynamic_cast<const NilExpr*>(e) || dynamic_cast<const StringLiteralExpr*>(e)
            || dynamic_cast<const IdentExpr*>(e)) return true;
        if (auto* b = dynamic_cast<const BoolExpr*>(e)) {
            return expr(b->lhs.get()) && expr(b->rhs.get()) && expr(b->bool_lhs.get()) && expr(b->bool_rhs.get());
        }
        if (auto* u = dynamic_cast<const UnaryExpr*>(e)) return !u->overload && expr(u->rhs.get());
        if (auto* b = dynamic_cast<const BinaryExpr*>(e)) return !b->overload && expr(b->lhs.get()) && expr(b->rhs.get());
        if (auto* a = dynamic_cast<const ArraySubscriptExpr*>(e)) {
            if (a->overload || !expr(a->array.get())) return false;
            for (const auto& i : a->subscript) if (!expr(i.get())) return false;
            return true;
        }
        if (auto* m = dynamic_cast<const MemberAccessExpr*>(e)) {
            if (m->symbol) return m->symbol->kind != SymbolKind::Function;
            return expr(m->target.get());
        }
        if (auto* c = dynamic_cast<const CastExpr*>(e)) return expr(c->value.get());
        if (auto* t = dynamic_cast<const TupleExpr*>(e)) {
            for (const auto& x : t->elements) if (!expr(x.get())) return false;
            return true;
        }
        if (auto* l = dynamic_cast<const ListExpr*>(e)) {
            for (const auto& x : l->elements) if (!expr(x.get())) return false;
            return true;
        }
        if (auto* f = dynamic_cast<const FormatExpr*>(e)) {
            for (const auto& p : f->parts) if (p.value && !printable(p.value.get())) return false;
            return true;
        }
        if (auto* p = dynamic_cast<const PrintExpr*>(e)) {
            for (const auto& x : p->values) if (!printable(x.get())) return false;
            return true;
        }
        if (auto* call = dynamic_cast<const FuncCallExpr*>(e)) {
            const SymbolInfo* fn = call->name->symbol;
            if (fn && fn->kind == SymbolKind::Enum) return args(call->args.get());
            return callee(fn, call->args.get());
        }
        if (auto* call = dynamic_cast<const MethodCallExpr*>(e)) {
            if (call->fieldCallee) return false;
            if (call->function) return callee(call->function, call->args.get());
            if (!call->target || !expr(call->target.get())) return false;
            TypeInfo t = evaluateExprType(call->target.get());
            if (t.kind == SymbolKind::Class || t.kind == SymbolKind::Channel) return false;
            return readOnlyMethod(call->method->ident) && args(call->args.get());
        }
        return false;
    }

    // 给局部变量赋值，或写入不持有资源的位置（整数字段、vector<int> 的元素……）都不会释放任何对象
    bool assignable(const Expr* target)
    {
        auto* id = dynamic_cast<const IdentExpr*>(target);
        if (id && id->symbol && locals.count(id->symbol) > 0) return true;
        if (!target || ownsResource(evaluateExprType(target))) return false;
        if (id) return true;
        if (auto* m = dynamic_cast<const MemberAccessExpr*>(target)) return !m->symbol && expr(m->target.get());
        if (auto* a = dynamic_cast<const ArraySubscriptExpr*>(target)) {
            SymbolKind k = evaluateExprType(a->array.get()).kind;
            if (k != SymbolKind::Vector && k != SymbolKind::Span && k != SymbolKind::Array) return false;
            return expr(a);
        }
        return false;
    }

    bool stmts(const StmtList* list)
    {
        if (!list) return true;
        for (const auto& s : list->stmts) if (!stmt(s.get())) return false;
        return true;
    }

    bool stmt(const Stmt* s)
    {
        if (!s) return true;
        if (auto* d = dynamic_cast<const DeclareStmt*>(s)) {
            if (d->name->symbol) locals.insert(d->name->symbol);
            return expr(d->expr.get());
        }
        if (auto* a = dynamic_cast<const AssignStmt*>(s)) {
            return !a->overload && !a->compoundValue && assignable(a->name.get()) && expr(a->expr.get());
        }
        if (auto* i = dynamic_cast<const IfStmt*>(s)) {
            return expr(i->condition.get()) && stmts(i->if_body.get()) && stmts(i->else_body.get());
        }
        if (auto* w = dynamic_cast<const WhileStmt*>(s)) return expr(w->condition.get()) && stmts(w->loop_body.get());
        if (auto* f = dynamic_cast<const ForStmt*>(s)) {
            return stmt(f->init.get()) && expr(f->condition.get()) && stmt(f->step.get()) && stmts(f->loop_body.get());
        }
        if (auto* e = dynamic_cast<const ExprStmt*>(s)) return expr(e->expr.get());
        if (dynamic_cast<const BreakStmt*>(s) || dynamic_cast<const ContinueStmt*>(s)) return true;
        if (auto* r = dynamic_cast<const ReturnStmt*>(s)) return expr(r->value.get());
        if (auto* m = dynamic_cast<const MultiDeclareStmt*>(s)) {
            for (bool fresh : m->isNew) if (!fresh) return false;
            return expr(m->expr.get());
        }
        if (auto* m = dynamic_cast<const MultiAssignStmt*>(s)) {
            for (const auto& t : m->targets) if (t && !assignable(t.get())) return false;
            return expr(m->expr.get());
        }
        if (auto* f = dynamic_cast<const ForInStmt*>(s)) {
            if (f->iterableType.kind == SymbolKind::Channel) return false;
            return expr(f->iterable.get()) && stmts(f->body.get());
        }
        return false;
    }

    bool func(const Func& fn)
    {
        if (fn.keepsObjects == 0) return false;
        if (fn.keepsObjects == 1 || fn.keepsObjects == 2) return true;   // 递归：假设满足，最后由根确认
        if (!fn.typeParams.empty() || !fn.captures.empty() || fn.return_value) return false;
        fn.keepsObjects = 2;
        auto saved = locals;
        if (fn.params) {
            for (const auto& p : fn.params->params) if (p->symbol) locals.insert(p->symbol);
        }
        bool ok = stmts(fn.stmts.get());
        locals = std::move(saved);
        fn.keepsObjects = ok ? 1 : 0;
        if (ok) tentative.push_back(&fn);
        return ok;
    }
};

} // namespace

bool keepsCallerObjects(const Func* fn)
{
    if (!fn) return false;
    if (fn->keepsObjects == 0 || fn->keepsObjects == 1) return fn->keepsObjects == 1;
    KeepsObjects analysis;
    bool ok = analysis.func(*fn);
    // 不满足时，途中依赖“根满足”这一假设得出的结论作废
    if (!ok) {
        for (const Func* f : analysis.tentative) f->keepsObjects = -1;
        fn->keepsObjects = 0;
    }
    return ok;
}

bool keepsCallerObjects(const StmtList* body)
{
    KeepsObjects analysis;
    bool ok = analysis.stmts(body);
    // 这里不是对某个函数的查询：途中依赖假设得出的结论一律不留
    if (!ok) for (const Func* f : analysis.tentative) f->keepsObjects = -1;
    return ok;
}

// 字段链 a.b.c，起点是稳定的所有者：只要没人改写字段，链上每一环都由前一环持有
static bool isStableFieldChain(const Expr* expr)
{
    if (auto* ref = dynamic_cast<const ExprRef*>(expr)) return isStableFieldChain(ref->target);
    auto* m = dynamic_cast<const MemberAccessExpr*>(expr);
    if (!m || m->symbol || !m->target) return false;
    if (evaluateExprType(m->target.get()).kind != SymbolKind::Class) return false;
    return isStableOwner(m->target.get()) || isStableFieldChain(m->target.get());
}

llvm::Value* stabilize(llvm::Value* val, const Expr* expr, bool laterMayRun, CodeGenContext& ctx)
{
    if (!val || !laterMayRun || llvm::isa<llvm::Constant>(val)) return val;
    TypeInfo type = evaluateExprType(expr);
    if (ownsResource(type) && !isStableOwner(expr) && !isOwnedTemp(val, ctx)) {
        return trackOwned(takeOwned(val, type, ctx), type, ctx);
    }
    return val;
}

void emitDefaultInit(llvm::Value* addr, const TypeInfo& type, CodeGenContext& ctx, bool createContainers)
{
    llvm::Type* valueType = typeInfoToLLVMValueType(type, ctx.context);
    if (!valueType) return;
    if (isAutoCreatedType(type) && createContainers) {
        ctx.builder.CreateStore(createContainer(type, ctx), addr);
    } else if (valueType->isAggregateType()) {
        ctx.builder.CreateMemSet(addr, ctx.builder.getInt8(0),
                                 ctx.module.getDataLayout().getTypeAllocSize(valueType), llvm::MaybeAlign());
        if (isValueAggregate(type) && createContainers) callFieldFn(ctx, type, FieldOp::Init, addr);
    } else {
        ctx.builder.CreateStore(llvm::Constant::getNullValue(valueType), addr);
    }
}

void bindVariable(llvm::Value* addr, const TypeInfo& type, CodeGenContext& ctx)
{
    if (ownsResource(type)) ctx.registerCleanup(addr, ownedKind(type), type);
}

void bindParameter(llvm::Argument& arg, SymbolInfo* symbol, const TypeInfo& type, CodeGenContext& ctx)
{
    if (!symbol) return;
    arg.setName(symbol->name);
    llvm::AllocaInst* alloca = createEntryAlloca(ctx, arg.getType(), symbol->name + ".addr");
    symbol->addr = alloca;
    symbol->value = &arg;
    // 实参由调用方保证在调用期间有效；只有形参会被改写或被捕获时才需要自己的引用
    bool borrowed = !symbol->isAssigned && !symbol->escapes;
    ctx.builder.CreateStore(borrowed ? &arg : takeOwned(&arg, type, ctx), alloca);
    if (!borrowed) bindVariable(alloca, type, ctx);
    debugDeclareVariable(ctx, symbol->name, alloca, type, nullptr, arg.getArgNo() + 1);
}

void emitReplace(llvm::Value* addr, llvm::Value* ownedVal, const TypeInfo& type, llvm::Value* owner, CodeGenContext& ctx)
{
    (void)owner;
    auto& b = ctx.builder;
    if (isRefType(type)) {
        // 先写入再释放旧值：旧值的析构可能再次访问该位置
        llvm::Value* old = b.CreateLoad(ptrTy(ctx), addr, "old");
        b.CreateStore(ownedVal, addr);
        b.CreateCall(runtimeFn(ctx, "vlang_release", voidTy(ctx), { ptrTy(ctx) }), { old });
    } else if (isSpanType(type)) {
        llvm::Value* ownerPtr = b.CreateStructGEP(vlangSpanType(ctx.context), addr, 2, "span.old.owner.ptr");
        llvm::Value* oldOwner = b.CreateLoad(ptrTy(ctx), ownerPtr, "span.old.owner");
        b.CreateStore(ownedVal, addr);
        b.CreateCall(runtimeFn(ctx, "vlang_release", voidTy(ctx), { ptrTy(ctx) }), { oldOwner });
    } else if (isValueAggregate(type) && ownsResource(type)) {
        llvm::AllocaInst* old = createEntryAlloca(ctx, ownedVal->getType(), "old.value");
        b.CreateStore(b.CreateLoad(ownedVal->getType(), addr), old);
        b.CreateStore(ownedVal, addr);
        callFieldFn(ctx, type, FieldOp::Drop, old);
    } else {
        b.CreateStore(ownedVal, addr);
    }
}

std::string describeType(const TypeInfo& type)
{
    std::string name = std::string(type.pointerLevel, '*');
    if (type.isVoid) return name + "void";
    if (type.kind == SymbolKind::Array) {
        for (size_t i = 0; i < type.dims.size(); ++i) name += (i ? ", " : "[") + std::to_string(type.dims[i]);
        return name + "]" + describeType(arrayElemType(type));
    }
    if (type.kind == SymbolKind::Class) return type.className; // 类类型的值就是引用
    if (type.kind == SymbolKind::Enum) return name + type.className;
    if (type.kind == SymbolKind::Weak) {
        return "weak " + (type.typeParams.empty() ? std::string("?") : describeType(type.typeParams[0]));
    }
    if (type.kind == SymbolKind::Simd) {
        const std::string elem = type.typeParams.empty() ? std::string("?") : describeType(type.typeParams[0]);
        if (type.lanes < 0) return "simd<" + elem + ">";
        return "simd<" + elem + ", " + std::to_string(type.lanes) + ">";
    }
    if (type.kind == SymbolKind::Span) {
        if (type.typeParams.empty()) return "span<?>";
        const TypeInfo& e = type.typeParams[0];
        return std::string("span<") + (e.isReadonly ? "readonly " : "") + describeType(e) + ">";
    }
    if (isCFuncType(type)) {
        std::string params;
        for (size_t i = 1; i < type.typeParams.size(); ++i) params += (i > 1 ? ", " : "") + describeType(type.typeParams[i]);
        return "extern \"C\" func(" + params + ") -> " + (type.typeParams.empty() ? std::string("?") : describeType(type.typeParams[0]));
    }
    if (type.kind == SymbolKind::RawPtr) {
        return "rawptr<" + (type.typeParams.empty() ? std::string("?") : describeType(type.typeParams[0])) + ">";
    }
    if (type.kind == SymbolKind::Sync) {
        return type.typeParams.empty() ? type.className : type.className + "<" + describeType(type.typeParams[0]) + ">";
    }
    if (type.isFloat || type.kind == SymbolKind::Float) return name + (type.floatBits == 64 ? "f64" : "float");
    if (type.kind == SymbolKind::Int || type.kind == SymbolKind::Pointer) {
        if (type.intBits == 1) return name + "bool";
        if (type.isUnsigned) {
            if (type.intBits == 8) return name + "u8";
            if (type.intBits == 16) return name + "u16";
            if (type.intBits == 32) return name + "u32";
            if (type.intBits == 64) return name + "u64";
        } else {
            if (type.intBits == 8) return name + "i8";
            if (type.intBits == 16) return name + "i16";
            if (type.intBits == 32) return name + "int";
            if (type.intBits == 64) return name + "i64";
        }
        return name + "int";
    }
    std::string base = SymbolName[static_cast<int>(type.kind)];
    std::transform(base.begin(), base.end(), base.begin(), ::tolower);
    if (!type.typeParams.empty()) {
        std::string params;
        for (const auto& param : type.typeParams) params += (params.empty() ? "" : ", ") + describeType(param);
        base += "<" + params + ">";
    }
    return name + base;
}

static std::string joinTypes(const std::vector<TypeInfo>& types, size_t first = 0)
{
    std::string text;
    for (size_t i = first; i < types.size(); ++i) text += (i > first ? ", " : "") + describeType(types[i]);
    return "(" + text + ")";
}

TypeInfo makeTupleType(std::vector<TypeInfo> elements)
{
    if (elements.size() == 1) return elements[0];
    TypeInfo type{ SymbolKind::Class, {}, 0, false, joinTypes(elements) };
    auto& layout = classFieldLayouts[type.className];
    layout.clear();
    for (const auto& element : elements) layout.emplace_back(std::to_string(layout.size()), element);
    type.typeParams = std::move(elements);
    return type;
}

TypeInfo makeFuncType(const TypeInfo& returnType, const std::vector<TypeInfo>& params)
{
    TypeInfo type{ SymbolKind::Class, {}, 1, false, "func" + joinTypes(params) + " -> " + describeType(returnType) };
    type.typeParams.push_back(returnType);
    type.typeParams.insert(type.typeParams.end(), params.begin(), params.end());
    return type;
}

bool isTupleType(const TypeInfo& type)
{
    return type.kind == SymbolKind::Class && type.pointerLevel == 0 && type.className.starts_with("(");
}

bool isFuncValueType(const TypeInfo& type)
{
    return type.kind == SymbolKind::Class && type.pointerLevel == 1 && type.className.starts_with("func(");
}

bool isErrorType(const TypeInfo& type)
{
    return type.kind == SymbolKind::Class && type.pointerLevel == 1 && isSubclassOf(type.className, "error");
}

bool isSubclassOf(const std::string& derived, const std::string& base)
{
    if (derived == base) return true;
    if (interfaceMethods.count(base)) return implementsInterface(derived, base); // 实现了接口的类可以当作接口使用
    auto it = classBases.find(derived);
    return it != classBases.end() && isSubclassOf(it->second, base);
}

static bool isFloatType(const TypeInfo& type)
{
    return type.isFloat || type.kind == SymbolKind::Float;
}

static bool sameType(const TypeInfo& a, const TypeInfo& b)
{
    if (a.pointerLevel != b.pointerLevel || a.className != b.className || isFloatType(a) != isFloatType(b)) return false;
    if (a.kind == SymbolKind::Array || b.kind == SymbolKind::Array) {
        if (a.kind != b.kind || a.dims != b.dims) return false;
        return sameType(arrayElemType(a), arrayElemType(b));
    }
    if (isFloatType(a) && a.floatBits != b.floatBits) return false;
    if (!isFloatType(a) && (a.kind != b.kind || a.intBits != b.intBits || a.isUnsigned != b.isUnsigned)) return false;
    return std::equal(a.typeParams.begin(), a.typeParams.end(), b.typeParams.begin(), b.typeParams.end(), sameType);
}

static llvm::Value* convertChecked(const ASTNode& node, const TypeInfo& source, bool isNil, bool known,
                                   llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx)
{
    llvm::Type* target = typeInfoToLLVMValueType(type, ctx.context);
    if (!val || !target) return val;
    if (isClassValueType(type) && structTypeNames.count(type.className) && source.kind == SymbolKind::Class
        && source.pointerLevel == 1 && source.className == type.className && val->getType()->isPointerTy()) {
        // struct 方法里的 this 是指向接收者的指针；按值使用时读出整个 struct（复制由调用方的 takeOwned 完成）
        return ctx.builder.CreateLoad(target, val, "this.value");
    }
    bool compatible = true;
    if (source.kind != SymbolKind::Invalid) {
        if (isCFuncType(type) || isCFuncType(source)) {
            compatible = isCFuncType(type) && (isNil || (isCFuncType(source) && sameType(type, source)));
        } else if (isRawPtrType(type) || isRawPtrType(source)) {
            compatible = (isRawPtrType(type) && isNil) || (isRawPtrType(type) && isRawPtrType(source) && sameType(type, source));
        } else if (isSpanType(type) || isSpanType(source)) {
            if (isSpanType(type) && isSpanType(source)) {
                TypeInfo te = spanElemType(type);
                TypeInfo se = spanElemType(source);
                const bool roOk = !se.isReadonly || te.isReadonly;
                te.isReadonly = se.isReadonly = false;
                compatible = roOk && sameType(te, se);
            } else {
                compatible = false;
            }
        } else if (isContainerType(type) || isContainerType(source) || type.kind == SymbolKind::Array || source.kind == SymbolKind::Array) {
            compatible = sameType(type, source);
        } else if (isStringType(type) || isStringType(source)) {
            compatible = isStringType(type) && isStringType(source);
        } else if (isWeakType(type)) {
            compatible = isNil || sameType(type, source)
                || (isObjectRefType(source) && !type.typeParams.empty() && !isFuncValueType(source)
                    && isSubclassOf(source.className, type.typeParams[0].className))
                || (isFuncValueType(source) && !type.typeParams.empty() && sameType(source, type.typeParams[0]));
            if (compatible && !isNil && !isWeakType(source)) {
                // 由强引用得到 weak：取得（或共享）目标的 weak 单元
                llvm::Value* cell = ctx.builder.CreateCall(
                    runtimeFn(ctx, "vlang_weak_new", ptrTy(ctx), { ptrTy(ctx) }), { val }, "weak");
                return trackOwned(cell, type, ctx);
            }
        } else if (isWeakType(source)) {
            compatible = false;
        } else if (type.kind == SymbolKind::Enum) {
            compatible = source.kind == SymbolKind::Enum && source.className == type.className;
        } else if (source.kind == SymbolKind::Enum && type.kind == SymbolKind::Int) {
            compatible = !isTaggedEnumType(source); // 无负载枚举隐式转为整数；带负载枚举不可转整数
        } else if (!type.className.empty() && !source.className.empty()) {
            // 子类对象的指针可以当作父类指针使用
            compatible = type.pointerLevel == source.pointerLevel
                && (type.className == source.className
                    || (type.pointerLevel == 1 && isSubclassOf(source.className, type.className)));
        } else if ((isFuncValueType(type) || isErrorType(type)) && source.pointerLevel > 0) {
            compatible = isNil;
        }
    }
    llvm::Type* from = val->getType();
    if (from != target) {
        // 字符串与类实例不参与隐式转换；整数中只有 0 可以当作空指针
        if (from->isAggregateType() || target->isAggregateType()) compatible = false;
        auto* constant = llvm::dyn_cast<llvm::Constant>(val);
        if (target->isPointerTy() && !from->isPointerTy() && !(constant && constant->isNullValue())) compatible = false;
    }
    if (!compatible) {
        std::string message = "类型不匹配：需要 " + describeType(type);
        if (known) message += "，实际为 " + (isNil ? "nil" : describeType(source));
        if (isWeakType(source) && !isWeakType(type)) message += "（weak 引用请用 .get() 取得对象）";
        if (type.kind == SymbolKind::Enum && source.kind == SymbolKind::Int) {
            message += "（整数转枚举请显式写作 " + type.className + "(...)）";
        }
        node.reportError(message);
        return nullptr;
    }
    return castTypedValue(val, source, type, ctx);
}

llvm::Value* convertValue(const ASTNode& node, const Expr* expr, llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx)
{
    // 浮点字面量赋给 f64 时直接以完整 double 精度生成，避免经 f32 截断
    if (auto* fnum = dynamic_cast<const FloatNumberExpr*>(expr)) {
        if ((type.kind == SymbolKind::Float || type.isFloat) && type.pointerLevel == 0 && type.floatBits == 64) {
            return llvm::ConstantFP::get(llvm::Type::getDoubleTy(ctx.context), fnum->value);
        }
    }
    return convertChecked(node, expr ? evaluateExprType(expr) : TypeInfo{}, dynamic_cast<const NilExpr*>(expr),
                          expr != nullptr, val, type, ctx);
}

bool isDoubleType(const TypeInfo& type)
{
    return isFloatType(type) && type.pointerLevel == 0 && type.floatBits == 64;
}

bool isPromotableToDouble(const Expr* expr)
{
    if (!expr) return false;
    if (auto* ref = dynamic_cast<const ExprRef*>(expr)) return isPromotableToDouble(ref->target);
    if (dynamic_cast<const FloatNumberExpr*>(expr)) return true;
    if (auto* u = dynamic_cast<const UnaryExpr*>(expr)) {
        if (u->overload || (u->op != '+' && u->op != '-')) return false;
        return isPromotableToDouble(u->rhs.get());
    }
    if (auto* b = dynamic_cast<const BinaryExpr*>(expr)) {
        if (b->overload) return false;
        if (b->op != '+' && b->op != '-' && b->op != '*' && b->op != '/') return false;
        const TypeInfo lt = evaluateExprType(b->lhs.get());
        const TypeInfo rt = evaluateExprType(b->rhs.get());
        const bool lFloat = isFloatType(lt) && lt.pointerLevel == 0;
        const bool rFloat = isFloatType(rt) && rt.pointerLevel == 0;
        if (!lFloat && !rFloat) return false;
        auto okSide = [](const Expr* side, const TypeInfo& t) {
            if (t.pointerLevel != 0) return false;
            if (isFloatType(t)) return t.floatBits == 64 || isPromotableToDouble(side);
            return t.kind == SymbolKind::Int || t.kind == SymbolKind::Enum;
        };
        if (!okSide(b->lhs.get(), lt) || !okSide(b->rhs.get(), rt)) return false;
        return isPromotableToDouble(b->lhs.get()) || isPromotableToDouble(b->rhs.get());
    }
    return false;
}

llvm::Value* emitExprAsDouble(const Expr* expr, CodeGenContext& ctx)
{
    if (!expr) return nullptr;
    if (auto* ref = dynamic_cast<const ExprRef*>(expr)) return emitExprAsDouble(ref->target, ctx);
    if (auto* fnum = dynamic_cast<const FloatNumberExpr*>(expr)) {
        return llvm::ConstantFP::get(llvm::Type::getDoubleTy(ctx.context), fnum->value);
    }
    if (auto* u = dynamic_cast<const UnaryExpr*>(expr)) {
        llvm::Value* v = emitExprAsDouble(u->rhs.get(), ctx);
        if (!v) return nullptr;
        return u->op == '+' ? v : ctx.builder.CreateFNeg(v);
    }
    if (auto* b = dynamic_cast<const BinaryExpr*>(expr)) {
        TypeInfo doubleType{ SymbolKind::Float, {}, 0, true };
        doubleType.floatBits = 64;
        auto emitSide = [&](const Expr* side, const TypeInfo& sideType) -> llvm::Value* {
            llvm::Value* v = isPromotableToDouble(side) ? emitExprAsDouble(side, ctx) : side->codeGen(ctx);
            if (!v) return nullptr;
            return castTypedValue(v, sideType, doubleType, ctx);
        };
        const TypeInfo lt = evaluateExprType(b->lhs.get());
        const TypeInfo rt = evaluateExprType(b->rhs.get());
        llvm::Value* lv = emitSide(b->lhs.get(), lt);
        lv = stabilize(lv, b->lhs.get(), mayRunCode(b->rhs.get()), ctx);
        llvm::Value* rv = emitSide(b->rhs.get(), rt);
        if (!lv || !rv) return nullptr;
        switch (b->op) {
        case '+': return ctx.builder.CreateFAdd(lv, rv, "fadd");
        case '-': return ctx.builder.CreateFSub(lv, rv, "fsub");
        case '*': return ctx.builder.CreateFMul(lv, rv, "fmul");
        case '/': return ctx.builder.CreateFDiv(lv, rv, "fdiv");
        }
    }
    llvm::Value* v = expr->codeGen(ctx);
    if (!v) return nullptr;
    TypeInfo doubleType{ SymbolKind::Float, {}, 0, true };
    doubleType.floatBits = 64;
    return castTypedValue(v, evaluateExprType(expr), doubleType, ctx);
}

llvm::Value* emitConvertedValue(const ASTNode& node, const Expr* expr, const TypeInfo& type, CodeGenContext& ctx, bool escapes)
{
    if (isCFuncType(type)) {
        bool handled = false;
        llvm::Value* fn = emitCFuncValue(node, expr, type, ctx, handled);
        if (handled) return fn;
    }
    if (isDoubleType(type) && isPromotableToDouble(expr)) return emitExprAsDouble(expr, ctx);
    llvm::Value* val = expr->codeGen(ctx);
    // Only the directly transferred allocation gets a hint. Constructor
    // arguments, conversions and calls that return existing objects keep
    // their own placement and normal reference counting.
    if (val && escapes && ctx.lifetimePlacement && dynamic_cast<const NewExpr*>(expr)) {
        auto* alloc = llvm::dyn_cast<llvm::CallInst>(val);
        if (alloc && alloc->getCalledFunction() == ctx.module.getFunction("vlang_alloc")) {
            alloc->setCalledFunction(ctx.module.getFunction("vlang_alloc_retained"));
        }
    }
    return val ? convertValue(node, expr, val, type, ctx) : nullptr;
}

llvm::Value* convertValue(const ASTNode& node, const TypeInfo& source, llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx)
{
    return convertChecked(node, source, val && llvm::isa<llvm::ConstantPointerNull>(val), true, val, type, ctx);
}

// ===== 左值 =====

SymbolInfo* identSymbol(const IdentExpr* ident)
{
    if (!ident) return nullptr;
    if (ident->symbol) return ident->symbol;
    return ident->scope ? ident->scope->lookup(ident->ident) : nullptr;
}

bool isLValue(const Expr* expr)
{
    if (auto* ref = dynamic_cast<const ExprRef*>(expr)) return isLValue(ref->target);
    if (auto* a = dynamic_cast<const ArraySubscriptExpr*>(expr); a && a->overload) return false; // operator [] 返回的是值
    if (auto* ident = dynamic_cast<const IdentExpr*>(expr)) {
        SymbolInfo* symbol = identSymbol(ident);
        return !symbol || symbol->kind != SymbolKind::Function;
    }
    if (auto* member = dynamic_cast<const MemberAccessExpr*>(expr)) return !member->symbol;
    if (auto* subscript = dynamic_cast<const ArraySubscriptExpr*>(expr)) {
        return !isStringType(evaluateExprType(subscript->array.get())); // 字符串不可修改
    }
    return false;
}

llvm::Value* emitAddress(const Expr* expr, CodeGenContext& ctx, llvm::Value** owner)
{
    if (auto* ref = dynamic_cast<const ExprRef*>(expr)) return emitAddress(ref->target, ctx, owner);
    if (auto* ident = dynamic_cast<const IdentExpr*>(expr)) {
        SymbolInfo* symbol = identSymbol(ident);
        if (!symbol || !symbol->addr) {
            ident->reportError("变量不可用：" + ident->ident + "（若为类字段，请通过 this 访问）");
            return nullptr;
        }
        if (owner) *owner = symbol->owner;
        return symbol->addr;
    }
    if (auto* subscript = dynamic_cast<const ArraySubscriptExpr*>(expr)) return subscript->getAddress(ctx);
    if (auto* member = dynamic_cast<const MemberAccessExpr*>(expr)) return member->getPointer(ctx, owner);
    expr->reportError("该表达式不是可寻址的左值");
    return nullptr;
}

llvm::Value* emitObjectPointer(const Expr* target, CodeGenContext& ctx)
{
    if (evaluateExprType(target).pointerLevel > 0) return target->codeGen(ctx);
    if (isLValue(target)) return emitAddress(target, ctx);
    llvm::Value* val = target->codeGen(ctx);
    if (!val) return nullptr;
    llvm::AllocaInst* tmp = createEntryAlloca(ctx, val->getType(), "obj.tmp");
    ctx.builder.CreateStore(val, tmp);
    return tmp;
}

llvm::Value* loadValue(llvm::Value* addr, const TypeInfo& type, CodeGenContext& ctx)
{
    llvm::Type* ty = typeInfoToLLVMValueType(type, ctx.context);
    return addr && ty ? ctx.builder.CreateLoad(ty, addr) : nullptr;
}

// ===== 容器元素 =====

static std::string containerPrefix(const TypeInfo& type)
{
    switch (type.kind) {
    case SymbolKind::Vector: return "vlang_vector_";
    case SymbolKind::Map:    return "vlang_map_";
    case SymbolKind::Deque:  return "vlang_deque_";
    case SymbolKind::Queue:  return "vlang_queue_";
    default:                 return "vlang_channel_";
    }
}

static llvm::Value* spill(llvm::Value* val, CodeGenContext& ctx)
{
    llvm::AllocaInst* tmp = createEntryAlloca(ctx, val->getType(), "elem.tmp");
    ctx.builder.CreateStore(val, tmp);
    return tmp;
}

llvm::Value* emitIndex(const Expr* index, const TypeInfo& container, CodeGenContext& ctx)
{
    llvm::Value* val = index->codeGen(ctx);
    if (!val) return nullptr;
    if (container.kind == SymbolKind::Map) return convertValue(*index, index, val, containerKeyType(container), ctx);
    if (!val->getType()->isIntegerTy()) {
        index->reportError("下标必须是整数");
        return nullptr;
    }
    return castValueToType(val, i64Ty(ctx), ctx);
}

llvm::Value* emitElementPointer(llvm::Value* containerPtr, const TypeInfo& container, llvm::Value* index, CodeGenContext& ctx)
{
    ensureContainerRuntimeDeclared(ctx);
    auto& b = ctx.builder;
    if (container.kind == SymbolKind::Vector && index->getType()->isIntegerTy(64)) {
        // 内联的 vlang_vector_get（ABI v1 的 VlangVector / VlangBuffer 布局）：在界内时直接算出槽位，
        // 越界时仍调用运行时，由它报错。这样循环里的下标访问可以被优化器内联、外提和向量化
        const uint64_t size = getTypeAllocSize(containerElemType(container), ctx);
        llvm::Function* fn = b.GetInsertBlock()->getParent();
        auto* fastBB = llvm::BasicBlock::Create(ctx.context, "vec.in", fn);
        auto* slowBB = llvm::BasicBlock::Create(ctx.context, "vec.out", fn);
        auto* doneBB = llvm::BasicBlock::Create(ctx.context, "vec.slot", fn);
        llvm::Value* len = b.CreateLoad(i64Ty(ctx), b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), containerPtr, 16), "vec.len");
        b.CreateCondBr(b.CreateICmpULT(index, len), fastBB, slowBB,
                       llvm::MDBuilder(ctx.context).createBranchWeights(1000, 1));
        b.SetInsertPoint(fastBB);
        llvm::Value* buf = b.CreateLoad(ptrTy(ctx), b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), containerPtr, 8), "vec.buf");
        llvm::Value* offset = b.CreateAdd(b.CreateMul(index, b.getInt64(size), "", true, true), b.getInt64(32), "", true, true);
        llvm::Value* fast = b.CreateInBoundsGEP(b.getInt8Ty(), buf, offset, "vec.elem");
        b.CreateBr(doneBB);
        b.SetInsertPoint(slowBB);
        llvm::Value* slow = b.CreateCall(ctx.module.getFunction("vlang_vector_get"), { containerPtr, index }, "elem.ptr");
        b.CreateBr(doneBB);
        b.SetInsertPoint(doneBB);
        auto* phi = b.CreatePHI(ptrTy(ctx), 2, "elem.ptr");
        phi->addIncoming(fast, fastBB);
        phi->addIncoming(slow, slowBB);
        return phi;
    }
    bool isMap = container.kind == SymbolKind::Map;
    llvm::Value* slot = b.CreateCall(ctx.module.getFunction(containerPrefix(container) + "get"),
                                     { containerPtr, isMap ? spill(index, ctx) : index }, "elem.ptr");
    TypeInfo elem = containerElemType(container);
    if (isMap && isContainerType(elem)) {
        // 键不存在时 map 自动插入零值；嵌套容器需要在此创建
        llvm::Function* fn = b.GetInsertBlock()->getParent();
        auto* createBB = llvm::BasicBlock::Create(ctx.context, "map.elem.create", fn);
        auto* doneBB = llvm::BasicBlock::Create(ctx.context, "map.elem.ready", fn);
        b.CreateCondBr(b.CreateIsNull(b.CreateLoad(ptrTy(ctx), slot)), createBB, doneBB);
        b.SetInsertPoint(createBB);
        b.CreateStore(createContainer(elem, ctx), slot);
        b.CreateBr(doneBB);
        b.SetInsertPoint(doneBB);
    }
    return slot;
}

void emitElementStore(llvm::Value* containerPtr, const TypeInfo& container, llvm::Value* index, llvm::Value* ownedVal, CodeGenContext& ctx)
{
    ensureContainerRuntimeDeclared(ctx);
    if (container.kind == SymbolKind::Vector && !ownsResource(containerElemType(container))
        && index->getType()->isIntegerTy(64)) {
        // 元素不持有资源：没有旧值要释放，直接写进槽位
        ctx.builder.CreateStore(ownedVal, emitElementPointer(containerPtr, container, index, ctx));
        return;
    }
    bool isMap = container.kind == SymbolKind::Map;
    ctx.builder.CreateCall(ctx.module.getFunction(containerPrefix(container) + "set"),
                           { containerPtr, isMap ? spill(index, ctx) : index, spill(ownedVal, ctx) });
}

// ===== 运算与调用 =====

// 整数除法与取余：除数为 0 时以源码位置 panic；有符号的 MIN / -1 按补码回绕（商为 MIN，余数为 0），
// 不交给硬件（x86 上会陷入）
static llvm::Value* emitIntDivision(const ASTNode& node, char op, llvm::Value* lhs, llvm::Value* rhs,
                                    bool isUnsigned, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    auto* ty = llvm::cast<llvm::IntegerType>(rhs->getType());
    auto* constDivisor = llvm::dyn_cast<llvm::ConstantInt>(rhs);
    if (!constDivisor || constDivisor->isZero()) {
        llvm::Function* fn = b.GetInsertBlock()->getParent();
        auto* zeroBB = llvm::BasicBlock::Create(ctx.context, "divzero", fn);
        auto* okBB = llvm::BasicBlock::Create(ctx.context, "divok", fn);
        b.CreateCondBr(b.CreateICmpEQ(rhs, llvm::ConstantInt::get(ty, 0)), zeroBB, okBB,
                       llvm::MDBuilder(ctx.context).createBranchWeights(1, 1 << 20));
        b.SetInsertPoint(zeroBB);
        std::string where = sourceFileName(node.fileId) + ":" + std::to_string(node.lineno) + ":" + std::to_string(node.column);
        b.CreateCall(runtimeFn(ctx, "vlang_panic", voidTy(ctx), { ptrTy(ctx) }),
                     { cString(ctx, where + ": 整数除以零") });
        b.CreateUnreachable();
        b.SetInsertPoint(okBB);
    }
    if (isUnsigned) {
        return op == '/' ? b.CreateUDiv(lhs, rhs, "udiv") : b.CreateURem(lhs, rhs, "urem");
    }
    if (constDivisor && !constDivisor->isMinusOne()) {
        return op == '/' ? b.CreateSDiv(lhs, rhs, "sdiv") : b.CreateSRem(lhs, rhs, "srem");
    }
    llvm::Value* isNegOne = b.CreateICmpEQ(rhs, llvm::ConstantInt::getSigned(ty, -1));
    llvm::Value* safe = b.CreateSelect(isNegOne, llvm::ConstantInt::get(ty, 1), rhs);
    if (op == '%') return b.CreateSRem(lhs, safe, "srem");
    return b.CreateSelect(isNegOne, b.CreateSub(llvm::ConstantInt::get(ty, 0), lhs), b.CreateSDiv(lhs, safe), "sdiv");
}

llvm::Value* emitArithmetic(const ASTNode& node, char op, llvm::Value* lhs, llvm::Value* rhs, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    if (lhs->getType()->isAggregateType() || rhs->getType()->isAggregateType()) {
        node.reportError("类实例不支持算术运算");
        return nullptr;
    }

    const std::string opName = op == 'l' ? "<<" : op == 'r' ? ">>" : std::string(1, op);
    if (lhs->getType()->isFloatingPointTy() || rhs->getType()->isFloatingPointTy()) {
        llvm::Type* fty = (lhs->getType()->isDoubleTy() || rhs->getType()->isDoubleTy()) ? b.getDoubleTy() : b.getFloatTy();
        lhs = castValueToType(lhs, fty, ctx);
        rhs = castValueToType(rhs, fty, ctx);
        switch (op) {
        case '+': return b.CreateFAdd(lhs, rhs, "fadd");
        case '-': return b.CreateFSub(lhs, rhs, "fsub");
        case '*': return b.CreateFMul(lhs, rhs, "fmul");
        case '/': return b.CreateFDiv(lhs, rhs, "fdiv");
        }
        node.reportError("浮点数不支持运算符 " + opName);
        return nullptr;
    }

    const bool isShift = op == 'l' || op == 'r';
    llvm::Type* ty = promotedIntType(lhs, isShift ? lhs : rhs, ctx);
    lhs = castValueToType(lhs, ty, ctx);
    rhs = castValueToType(rhs, ty, ctx);
    // 移位量按位宽取模，避免越界移位的未定义行为
    if (isShift) rhs = b.CreateAnd(rhs, llvm::ConstantInt::get(ty, ty->getIntegerBitWidth() - 1));
    switch (op) {
    case '&': return b.CreateAnd(lhs, rhs, "and");
    case '|': return b.CreateOr(lhs, rhs, "or");
    case '^': return b.CreateXor(lhs, rhs, "xor");
    case 'l': return b.CreateShl(lhs, rhs, "shl");
    case 'r': return b.CreateAShr(lhs, rhs, "shr");
    case '+': return b.CreateAdd(lhs, rhs, "add");
    case '-': return b.CreateSub(lhs, rhs, "sub");
    case '*': return b.CreateMul(lhs, rhs, "mul");
    case '/':
    case '%': return emitIntDivision(node, op, lhs, rhs, false, ctx);
    }
    node.reportError("不支持的二元运算符: " + opName);
    return nullptr;
}

llvm::Value* emitArithmetic(const ASTNode& node, char op, llvm::Value* lhs, llvm::Value* rhs,
                            const TypeInfo& lhsType, const TypeInfo& rhsType, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    if (!lhs || !rhs) return nullptr;
    if (isSimdType(lhsType) || isSimdType(rhsType)) return emitSimdBinary(node, op, lhs, rhs, lhsType, rhsType, ctx);
    if (isStringType(lhsType) || isStringType(rhsType)) {
        if (op != '+') {
            node.reportError("字符串仅支持 + 运算（拼接）");
            return nullptr;
        }
        if (!isStringType(lhsType) || !isStringType(rhsType)) {
            node.reportError("字符串拼接要求两侧均为字符串类型");
            return nullptr;
        }
        return emitStringConcat(lhs, rhs, ctx);
    }
    if (lhs->getType()->isPointerTy() || rhs->getType()->isPointerTy()) {
        node.reportError("引用类型不支持算术运算");
        return nullptr;
    }
    if (lhs->getType()->isAggregateType() || rhs->getType()->isAggregateType()) {
        node.reportError("类实例不支持算术运算");
        return nullptr;
    }

    const std::string opName = op == 'l' ? "<<" : op == 'r' ? ">>" : std::string(1, op);
    if (lhs->getType()->isFloatingPointTy() || rhs->getType()->isFloatingPointTy()) {
        TypeInfo ftype{ SymbolKind::Float, {}, 0, true };
        ftype.floatBits = (lhs->getType()->isDoubleTy() || rhs->getType()->isDoubleTy()) ? 64 : 32;
        lhs = castTypedValue(lhs, lhsType, ftype, ctx);
        rhs = castTypedValue(rhs, rhsType, ftype, ctx);
        switch (op) {
        case '+': return b.CreateFAdd(lhs, rhs, "fadd");
        case '-': return b.CreateFSub(lhs, rhs, "fsub");
        case '*': return b.CreateFMul(lhs, rhs, "fmul");
        case '/': return b.CreateFDiv(lhs, rhs, "fdiv");
        }
        node.reportError("浮点数不支持运算符 " + opName);
        return nullptr;
    }

    const bool isShift = op == 'l' || op == 'r';
    llvm::Type* ty = promotedIntType(lhs, isShift ? lhs : rhs, ctx);
    TypeInfo dstInt{ SymbolKind::Int, {}, 0 };
    dstInt.intBits = static_cast<int>(ty->getIntegerBitWidth());
    bool isUnsignedOp = false;
    if (isShift) {
        isUnsignedOp = lhsType.isUnsigned && lhsType.intBits >= 32;
    } else {
        bool lu = lhsType.isUnsigned && lhsType.intBits >= 32;
        bool ru = rhsType.isUnsigned && rhsType.intBits >= 32;
        isUnsignedOp = (lu && ru) || (lu && lhsType.intBits >= rhsType.intBits) || (ru && rhsType.intBits >= lhsType.intBits);
    }
    dstInt.isUnsigned = isUnsignedOp;
    lhs = castTypedValue(lhs, lhsType, dstInt, ctx);
    rhs = castTypedValue(rhs, rhsType, dstInt, ctx);
    if (isShift) rhs = b.CreateAnd(rhs, llvm::ConstantInt::get(ty, ty->getIntegerBitWidth() - 1));
    switch (op) {
    case '&': return b.CreateAnd(lhs, rhs, "and");
    case '|': return b.CreateOr(lhs, rhs, "or");
    case '^': return b.CreateXor(lhs, rhs, "xor");
    case 'l': return b.CreateShl(lhs, rhs, "shl");
    case 'r': return isUnsignedOp ? b.CreateLShr(lhs, rhs, "lshr") : b.CreateAShr(lhs, rhs, "ashr");
    case '+': return b.CreateAdd(lhs, rhs, "add");
    case '-': return b.CreateSub(lhs, rhs, "sub");
    case '*': return b.CreateMul(lhs, rhs, "mul");
    case '/':
    case '%': return emitIntDivision(node, op, lhs, rhs, isUnsignedOp, ctx);
    }
    node.reportError("不支持的二元运算符: " + opName);
    return nullptr;
}

llvm::Type* promotedIntType(llvm::Value* lhs, llvm::Value* rhs, CodeGenContext& ctx)
{
    return lhs->getType()->isIntegerTy(64) || rhs->getType()->isIntegerTy(64) ? i64Ty(ctx) : i32Ty(ctx);
}

bool emitArguments(const ASTNode& node, const ArgList* args, const std::vector<TypeInfo>& paramTypes,
                   std::vector<llvm::Value*>& out, CodeGenContext& ctx, bool runsUserCode, const Func* callee)
{
    // 被调函数不改写已有对象时，稳定所有者的字段链在调用期间一直有人持有，不必再持有一份
    const bool calleeKeeps = runsUserCode && keepsCallerObjects(callee);
    size_t count = args ? args->args.size() : 0;
    if (count != paramTypes.size()) {
        node.reportError("参数数量不匹配：需要 " + std::to_string(paramTypes.size())
                         + " 个，传入 " + std::to_string(count) + " 个");
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        const Expr* expr = args->args[i].get();
        const TypeInfo& type = paramTypes[i];
        llvm::Value* val = emitConvertedValue(node, expr, type, ctx);
        if (!val) return false;
        // 形参是借用的：被调函数执行用户代码时可能释放实参的持有者，因此不稳定的引用要先持有一份
        bool laterArgsRun = false;
        for (size_t j = i + 1; j < count && !laterArgsRun; ++j) laterArgsRun = mayRunCode(args->args[j].get());
        bool laterMayRun = laterArgsRun || (runsUserCode && ownsResource(type));
        if (!laterArgsRun && calleeKeeps && isStableFieldChain(expr)) laterMayRun = false;
        out.push_back(stabilize(val, expr, laterMayRun, ctx));
    }
    return true;
}

llvm::Value* finishCall(llvm::Value* call, const TypeInfo& returnType, CodeGenContext& ctx)
{
    if (call->getType()->isVoidTy()) return ctx.builder.getInt32(0);
    return trackOwned(call, returnType, ctx); // 返回值带一个引用
}

llvm::Value* emitCall(const ASTNode& node, SymbolInfo* function, const ArgList* args, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    std::vector<llvm::Value*> values;
    bool isForeign = function->isBuiltin || function->isExtern;
    if (function->isExtern) {
        size_t count = args ? args->args.size() : 0;
        if (function->isVariadic ? (count < function->paramTypes.size()) : (count != function->paramTypes.size())) {
            node.reportError("外部函数参数数量不匹配：" + function->name);
            return nullptr;
        }
        for (size_t i = 0; i < count; ++i) {
            const Expr* expr = args->args[i].get();
            llvm::Value* val = nullptr;
            if (i < function->paramTypes.size()) {
                val = emitConvertedValue(node, expr, function->paramTypes[i], ctx);
                if (!val) return nullptr;
            } else {
                val = expr->codeGen(ctx);
                if (!val) return nullptr;
                // C 可变参数默认提升：float -> double，窄整数 -> i32，string -> char*
                TypeInfo argTy = evaluateExprType(expr);
                if (isStringType(argTy)) val = stringData(val, ctx);
                else if (val->getType()->isFloatTy()) val = b.CreateFPExt(val, b.getDoubleTy(), "va.fpext");
                else if (val->getType()->isIntegerTy() && val->getType()->getIntegerBitWidth() < 32) {
                    val = b.CreateIntCast(val, i32Ty(ctx), !argTy.isUnsigned, "va.intprom");
                }
            }
            values.push_back(val);
        }
    } else {
        if (!emitArguments(node, args, function->paramTypes, values, ctx, !isForeign, function->funcDef)) return nullptr;
    }

    if (!isForeign) {
        auto* callee = llvm::cast_or_null<llvm::Function>(function->value);
        if (!callee) {
            node.reportError("函数: " + function->name + " 未定义");
            return nullptr;
        }
        if (function->funcDef) {
            for (auto* captured : function->funcDef->captures) {
                if (!captured->addr) {
                    node.reportError("捕获变量: " + captured->name + " 在调用点不可用");
                    return nullptr;
                }
                values.push_back(captured->addr);
            }
        }
        return finishCall(b.CreateCall(callee, values), function->returnType, ctx);
    }

    // 内置的运行时函数直接收发字符串引用；extern C 函数以 char* 收发字符串
    declareRuntime(ctx);
    llvm::Function* callee = ctx.module.getFunction(function->llvmName);
    if (!callee && function->isBuiltin) callee = archWrapper(function->llvmName, ctx);
    if (!callee && function->isBuiltin) {
        auto cType = [&](const TypeInfo& type) -> llvm::Type* {
            if (type.isVoid && type.pointerLevel == 0) return voidTy(ctx);
            if (isSpanType(type)) return ptrTy(ctx);
            llvm::Type* ty = typeInfoToLLVMValueType(type, ctx.context);
            return ty->isIntegerTy() && ty->getIntegerBitWidth() < 32 ? i32Ty(ctx) : ty;
        };
        std::vector<llvm::Type*> types;
        for (const auto& type : function->paramTypes) types.push_back(cType(type));
        callee = llvm::cast<llvm::Function>(runtimeFn(ctx, function->llvmName, cType(function->returnType), types).getCallee());
    }
    if (!callee) {
        node.reportError("函数: " + function->name + " LLVM 声明未找到");
        return nullptr;
    }
    std::vector<llvm::Value*> cArgs;
    for (size_t i = 0; i < values.size(); ++i) {
        if (i < function->paramTypes.size() && isSpanType(function->paramTypes[i])) {
            cArgs.push_back(spill(values[i], ctx));
        } else if (i < function->paramTypes.size() && function->isExtern && isStringType(function->paramTypes[i])) {
            cArgs.push_back(stringData(values[i], ctx));
        } else {
            cArgs.push_back(values[i]);
        }
    }
    // std.set_default_executor：运行时按 Executor 接口的标识找方法表
    if (function->llvmName == "vlang_set_default_executor") cArgs.push_back(interfaceId("Executor", ctx));
    llvm::FunctionType* fnTy = callee->getFunctionType();
    if (fnTy->isVarArg() ? (cArgs.size() < fnTy->getNumParams()) : (cArgs.size() != fnTy->getNumParams())) {
        node.reportError("外部函数 " + function->name + " 的参数与已有声明不一致");
        return nullptr;
    }
    for (size_t i = 0; i < fnTy->getNumParams(); ++i) {
        cArgs[i] = castValueToType(cArgs[i], fnTy->getParamType(static_cast<unsigned>(i)), ctx);
    }
    llvm::Value* result = b.CreateCall(callee, cArgs);
    const TypeInfo& returnType = function->returnType;
    if (isStringType(returnType) && function->isExtern) {
        // C 函数返回的 char* 是借用的：复制为字符串
        llvm::Value* str = b.CreateCall(runtimeFn(ctx, "vlang_string_from_cstr", ptrTy(ctx), { ptrTy(ctx) }), { result });
        return trackOwned(str, returnType, ctx);
    }
    if (result->getType()->isVoidTy() || returnType.kind == SymbolKind::Invalid) return b.getInt32(0);
    if (ownsResource(returnType)) return trackOwned(result, returnType, ctx); // 运行时函数返回新的引用
    return castValueToType(result, typeInfoToLLVMValueType(returnType, ctx.context), ctx);
}

bool moveLocal(const Expr* expr, llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx)
{
    auto* ident = dynamic_cast<const IdentExpr*>(expr);
    SymbolInfo* symbol = ident ? identSymbol(ident) : nullptr;
    if (!symbol || !symbol->addr || !ownsResource(type) || hasPendingDefer(ctx)) return false;
    // 为保证有效而另外复制过的值不对应变量的当前内容
    if (std::any_of(ctx.ownedTemps.begin(), ctx.ownedTemps.end(), [&](const auto& t) { return t.first == val; })) return false;
    for (const auto& scope : ctx.cleanupStack) {
        for (const auto& entry : scope) {
            if (entry.addr != symbol->addr || entry.kind != ownedKind(type)) continue;
            ctx.builder.CreateStore(llvm::Constant::getNullValue(val->getType()), entry.addr);
            return true;
        }
    }
    return false;
}

llvm::Value* takeOwnedFrom(const Expr* expr, llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx)
{
    // 局部变量最后一次使用（语义分析标出）、不需要转换类型时，把变量里的引用直接交出去
    auto* ident = dynamic_cast<const IdentExpr*>(expr);
    if (ident && ident->lastUse && sameType(evaluateExprType(ident), type) && moveLocal(ident, val, type, ctx)) {
        return val;
    }
    return takeOwned(val, type, ctx);
}

void emitLeaveFunction(CodeGenContext& ctx, bool hasValue)
{
    (void)hasValue;
    // 返回值已在返回槽中持有一个引用，局部变量与 defer 可以照常清理
    flushTemps(ctx);
    emitCleanupDownTo(ctx, 0);
    ctx.builder.CreateBr(ctx.returnBlock);
}

void emitReturn(const ASTNode& node, const Expr* value, CodeGenContext& ctx)
{
    if (!ctx.returnBlock) {
        node.reportError("return 语句只能在函数内使用");
        return;
    }
    if (value) {
        if (ctx.retAlloca) {
            const TypeInfo& type = ctx.returnType;
            llvm::Value* val = emitConvertedValue(node, value, type, ctx, true);
            if (!val) return;
            // 返回本函数拥有的变量：直接移出，避免复制
            if (!moveLocal(value, val, type, ctx)) val = takeOwned(val, type, ctx);
            ctx.builder.CreateStore(val, ctx.retAlloca);
        } else {
            if (!value->codeGen(ctx)) return;
        }
    } else if (ctx.retAlloca && ownsResource(ctx.returnType)) {
        emitDefaultInit(ctx.retAlloca, ctx.returnType, ctx); // 未写 return：容器也要是可用的空容器
    }
    emitLeaveFunction(ctx, value != nullptr);

    // 后续语句不可达，放入独立的块
    ctx.currentBlock = llvm::BasicBlock::Create(ctx.context, "return.dead", ctx.builder.GetInsertBlock()->getParent());
    ctx.builder.SetInsertPoint(ctx.currentBlock);
}

// ===== 函数值 =====
// 函数值指向一个 GC 对象，首字段为代码地址，其后是捕获的变量。代码的第一个参数为该对象自身

static llvm::FunctionType* closureFunctionType(const TypeInfo& type, CodeGenContext& ctx)
{
    std::vector<llvm::Type*> args{ ptrTy(ctx) };
    for (size_t i = 1; i < type.typeParams.size(); ++i) {
        args.push_back(typeInfoToLLVMType(type.typeParams[i], ctx.context, true));
        if (!args.back()) return nullptr;
    }
    return llvm::FunctionType::get(returnLLVMType(type.typeParams[0], ctx), args, false);
}

static llvm::Value* allocateObject(llvm::Constant* type, CodeGenContext& ctx)
{
    return ctx.builder.CreateCall(runtimeFn(ctx, "vlang_alloc", ptrTy(ctx), { ptrTy(ctx), i64Ty(ctx) }),
                                  { type, ctx.builder.getInt64(0) }, "obj");
}

llvm::Value* emitNewObject(const std::string& className, CodeGenContext& ctx)
{
    declareRuntime(ctx);
    return allocateObject(getClassType(className, ctx), ctx);
}

// ===== extern "C" func：C 函数指针 =====

llvm::FunctionType* cFunctionType(const TypeInfo& type, CodeGenContext& ctx)
{
    std::vector<llvm::Type*> params;
    for (size_t i = 1; i < type.typeParams.size(); ++i) params.push_back(typeInfoToLLVMValueType(type.typeParams[i], ctx.context));
    return llvm::FunctionType::get(returnLLVMType(type.typeParams[0], ctx), params, false);
}

// 窄整数按 C 约定做零 / 符号扩展（RISC-V、AArch64 的调用方和被调方都依赖它）
static llvm::Attribute::AttrKind cExtKind(const TypeInfo& t)
{
    if (t.kind != SymbolKind::Int || t.pointerLevel != 0 || t.isFloat || t.intBits >= 32) return llvm::Attribute::None;
    return (t.isUnsigned || t.intBits == 1) ? llvm::Attribute::ZExt : llvm::Attribute::SExt;
}

template <typename T>
static void addCExtAttrsTo(const TypeInfo& type, T* target)
{
    if (type.typeParams.empty()) return;
    if (auto k = cExtKind(type.typeParams[0]); k != llvm::Attribute::None && !type.typeParams[0].isVoid) target->addRetAttr(k);
    for (size_t i = 1; i < type.typeParams.size(); ++i) {
        if (auto k = cExtKind(type.typeParams[i]); k != llvm::Attribute::None) target->addParamAttr(static_cast<unsigned>(i - 1), k);
    }
}

void addCExtAttrs(const TypeInfo& type, llvm::CallInst* call) { addCExtAttrsTo(type, call); }
static void addCExtAttrs(const TypeInfo& type, llvm::Function* fn) { addCExtAttrsTo(type, fn); }

static bool sameSignature(const TypeInfo& ret, const std::vector<TypeInfo>& params, const TypeInfo& cfunc)
{
    const std::vector<TypeInfo> want(cfunc.typeParams.begin() + 1, cfunc.typeParams.end());
    return makeFuncType(ret, params).className == makeFuncType(cfunc.typeParams[0], want).className;
}

// 把 expr 转成 extern "C" func 值：顶层函数（含 extern "C" 函数）的名字、不捕获变量的匿名函数。
// handled 为 false 时由普通转换处理（nil、同类型的 extern "C" func 值）。
llvm::Value* emitCFuncValue(const ASTNode& node, const Expr* expr, const TypeInfo& type, CodeGenContext& ctx, bool& handled)
{
    handled = false;
    while (auto* ref = dynamic_cast<const ExprRef*>(expr)) expr = ref->target;
    const std::string want = describeType(type);
    if (auto* ident = dynamic_cast<const IdentExpr*>(expr)) {
        SymbolInfo* fsym = identSymbol(ident);
        if (fsym && fsym->kind == SymbolKind::Function) {
        handled = true;
        if (!sameSignature(fsym->returnType, fsym->paramTypes, type)) {
            expr->reportError("函数 " + ident->ident + " 的类型 " + describeType(makeFuncType(fsym->returnType, fsym->paramTypes))
                              + " 与 " + want + " 不一致");
            return nullptr;
        }
        llvm::Function* fn = llvm::dyn_cast_or_null<llvm::Function>(fsym->value);
        if (!fn) fn = ctx.module.getFunction(fsym->llvmName.empty() ? fsym->name : fsym->llvmName);
        if (!fn) {
            expr->reportError("函数 " + ident->ident + " 不能作为 C 函数指针使用");
            return nullptr;
        }
        if (!fn->isDeclaration()) addCExtAttrs(type, fn);
        return fn;
        }
    }
    if (auto* lambda = dynamic_cast<const LambdaExpr*>(expr)) {
        handled = true;
        if (!lambda->captures.empty()) {
            expr->reportError("捕获了外部变量（" + lambda->captures[0]->name + "）的匿名函数不能作为 " + want
                              + "：C 函数指针没有地方存放捕获的变量。上下文经 C 的 void* 参数传递，或把闭包对象交给 C（rawptr<void>(f)）");
            return nullptr;
        }
        std::vector<TypeInfo> params;
        if (lambda->params) for (const auto& p : lambda->params->params) params.push_back(p->type);
        if (!sameSignature(lambda->returnType, params, type)) {
            expr->reportError("匿名函数的类型 " + describeType(makeFuncType(lambda->returnType, params)) + " 与 " + want + " 不一致");
            return nullptr;
        }
        const std::string name = "__cfunc." + std::to_string(lambda->fileId) + "." + std::to_string(nextFileCounter("cfunc", lambda->fileId));
        auto* fn = llvm::Function::Create(cFunctionType(type, ctx), llvm::Function::InternalLinkage, name, ctx.module);
        addCExtAttrs(type, fn);
        emitFunctionBody(ctx, fn, lambda->returnType, [&] {
            if (lambda->params) {
                unsigned idx = 0;
                for (const auto& param : lambda->params->params) {
                    bindParameter(*fn->getArg(idx++), lambda->bodyScope->lookupLocal(param->ident), param->type, ctx);
                }
            }
            lambda->body->codeGen(ctx);
            emitReturn(*lambda, nullptr, ctx);
        }, lambda, "<lambda>");
        return fn;
    }
    if (isFuncValueType(evaluateExprType(expr))) {
        handled = true;
        expr->reportError("函数值（参数、变量、捕获变量的匿名函数）是闭包，不能转成 " + want
                          + "；只有顶层函数的名字和不捕获变量的匿名函数可以。要把闭包对象交给 C，在 unsafe 中写 rawptr<void>(f)");
        return nullptr;
    }
    return nullptr;
}

llvm::Value* emitFunctionValue(const ASTNode& node, SymbolInfo* function, CodeGenContext& ctx)
{
    if (function->isExtern) {
        node.reportError("外部函数 " + function->name + " 不能直接作为 vLang 函数值使用，请用匿名函数包装"
                         "（要得到 C 函数指针，把它赋给 extern \"C\" func 类型的变量或参数）");
        return nullptr;
    }
    auto* callee = llvm::cast_or_null<llvm::Function>(function->value);
    if (!callee) {
        node.reportError("函数: " + function->name + " 不能作为值使用");
        return nullptr;
    }
    // 普通函数的函数值是静态的不朽对象：{ 头部, 转发函数 }，转发函数丢弃首个参数后调用原函数
    const std::string name = "__vlang_fnval." + callee->getName().str();
    if (auto* existing = ctx.module.getNamedGlobal(name)) {
        return llvm::ConstantExpr::getInBoundsGetElementPtr(ctx.builder.getInt8Ty(), existing, ctx.builder.getInt64(16));
    }
    auto* thunk = llvm::Function::Create(closureFunctionType(typeInfoFromSymbol(function), ctx),
                                         llvm::Function::InternalLinkage, name + ".thunk", ctx.module);
    {
        FunctionScope scope(ctx);
        ctx.currentFunction = thunk;
        ctx.builder.SetInsertPoint(llvm::BasicBlock::Create(ctx.context, "entry", thunk));
        std::vector<llvm::Value*> args;
        for (auto& arg : thunk->args()) {
            if (arg.getArgNo() > 0) args.push_back(&arg);
        }
        llvm::Value* result = ctx.builder.CreateCall(callee, args);
        if (result->getType()->isVoidTy()) ctx.builder.CreateRetVoid();
        else ctx.builder.CreateRet(result);
    }
    const std::string typeName = "__vlang_type.$fnval";
    llvm::Constant* type = ctx.module.getNamedGlobal(typeName);
    if (!type) type = makeTypeDescriptor(ctx, typeName, 4, 8, nullptr, nullptr, nullptr, "func");
    auto* objTy = llvm::StructType::get(ctx.context, { i32Ty(ctx), i32Ty(ctx), ptrTy(ctx), ptrTy(ctx) });
    auto* init = llvm::ConstantStruct::get(objTy, { ctx.builder.getInt32(1), ctx.builder.getInt32(1), type, thunk });
    auto* global = new llvm::GlobalVariable(ctx.module, objTy, false, llvm::GlobalValue::InternalLinkage, init, name);
    global->setAlignment(llvm::Align(16));
    return llvm::ConstantExpr::getInBoundsGetElementPtr(ctx.builder.getInt8Ty(), global, ctx.builder.getInt64(16));
}

llvm::Value* emitValueCall(const ASTNode& node, const Expr* callee, const ArgList* args, CodeGenContext& ctx)
{
    const TypeInfo type = evaluateExprType(callee);
    if (isCFuncType(type)) {
        // C 函数指针：按 C 约定直接调用，没有闭包参数
        llvm::Value* fnPtr = callee->codeGen(ctx);
        if (!fnPtr) return nullptr;
        std::vector<llvm::Value*> values;
        if (!emitArguments(node, args, { type.typeParams.begin() + 1, type.typeParams.end() }, values, ctx, false)) return nullptr;
        llvm::FunctionType* fnType = cFunctionType(type, ctx);
        for (size_t i = 0; i < values.size(); ++i) {
            values[i] = castValueToType(values[i], fnType->getParamType(static_cast<unsigned>(i)), ctx);
        }
        llvm::CallInst* call = ctx.builder.CreateCall(fnType, fnPtr, values);
        addCExtAttrs(type, call);
        if (call->getType()->isVoidTy()) return ctx.builder.getInt32(0);
        return castValueToType(call, typeInfoToLLVMValueType(type.typeParams[0], ctx.context), ctx);
    }
    if (!isFuncValueType(type)) {
        node.reportError("不是函数，无法调用：" + describeType(type));
        return nullptr;
    }
    llvm::Value* closure = callee->codeGen(ctx);
    if (!closure) return nullptr;
    // 函数体执行期间捕获对象必须存活：持有者不稳定时先持有一份
    closure = stabilize(closure, callee, true, ctx);
    emitNilCheck(closure, node, ctx, ": 调用了为 nil 的函数值");
    std::vector<llvm::Value*> values{ closure };
    if (!emitArguments(node, args, { type.typeParams.begin() + 1, type.typeParams.end() }, values, ctx)) return nullptr;
    llvm::FunctionType* fnType = closureFunctionType(type, ctx);
    llvm::Value* code = ctx.builder.CreateLoad(ptrTy(ctx), closure, "closure.code");
    return finishCall(ctx.builder.CreateCall(fnType, code, values), type.typeParams[0], ctx);
}

bool needsOwner(const TypeInfo& type)
{
    (void)type;
    return false;
}

llvm::Value* emitClosure(const LambdaExpr& lambda, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    const std::string className = "__closure." + std::to_string(lambda.fileId) + "."
                                + std::to_string(nextFileCounter("closure", lambda.fileId));
    const TypeInfo type = evaluateExprType(&lambda);
    llvm::FunctionType* fnType = closureFunctionType(type, ctx);
    if (!fnType) {
        lambda.reportError("匿名函数的参数类型未知");
        return nullptr;
    }

    // 捕获对象作为一个匿名类，其字段资源由类的通用机制管理
    TypeInfo codeType{ SymbolKind::Int, {}, 0 };
    codeType.intBits = 64;
    std::vector<std::pair<std::string, TypeInfo>> layout{ { "$code", codeType } };
    std::vector<llvm::Type*> fieldTypes{ ptrTy(ctx) };
    for (auto* symbol : lambda.captures) {
        if (!symbol->addr) {
            lambda.reportError("捕获变量: " + symbol->name + " 不可用");
            return nullptr;
        }
        layout.emplace_back(symbol->name, typeInfoFromSymbol(symbol));
        fieldTypes.push_back(typeInfoToLLVMValueType(layout.back().second, ctx.context));
    }
    classFieldLayouts[className] = layout;
    auto* structTy = classStructTypes[className] = llvm::StructType::create(ctx.context, fieldTypes, className);

    auto* fn = llvm::Function::Create(fnType, llvm::Function::InternalLinkage, className + ".call", ctx.module);
    (void)structTy;
    llvm::Value* obj = nullptr;
    if (lambda.captures.empty()) {
        // 不捕获任何变量：和具名函数的函数值一样，是一个静态的不朽对象，不用每次分配
        const std::string typeName = "__vlang_type.$fnval";
        llvm::Constant* fnvalType = ctx.module.getNamedGlobal(typeName);
        if (!fnvalType) fnvalType = makeTypeDescriptor(ctx, typeName, 4, 8, nullptr, nullptr, nullptr, "func");
        auto* objTy = llvm::StructType::get(ctx.context, { i32Ty(ctx), i32Ty(ctx), ptrTy(ctx), ptrTy(ctx) });
        auto* init = llvm::ConstantStruct::get(objTy, { b.getInt32(1), b.getInt32(1), fnvalType, fn });
        auto* global = new llvm::GlobalVariable(ctx.module, objTy, false, llvm::GlobalValue::InternalLinkage, init,
                                                className + ".value");
        global->setAlignment(llvm::Align(16));
        obj = llvm::ConstantExpr::getInBoundsGetElementPtr(b.getInt8Ty(), global, b.getInt64(16));
    } else {
        obj = emitNewObject(className, ctx);
        b.CreateStore(fn, obj);
    }
    for (size_t i = 0; i < lambda.captures.size(); ++i) {
        auto* symbol = lambda.captures[i];
        llvm::Value* source = symbol->addr;
        if (symbol->isFuncParam) source = b.CreateLoad(ptrTy(ctx), source); // 数组形参保存的是指向数组的指针
        llvm::Value* val = takeOwned(b.CreateLoad(fieldTypes[i + 1], source), layout[i + 1].second, ctx);
        b.CreateStore(val, b.CreateStructGEP(structTy, obj, static_cast<unsigned>(i + 1)));
    }

    std::vector<std::pair<llvm::Value*, llvm::Value*>> outer;
    for (auto* symbol : lambda.captures) outer.emplace_back(symbol->addr, symbol->owner);
    emitFunctionBody(ctx, fn, lambda.returnType, [&] {
        // 捕获对象由调用方保证在执行期间存活
        llvm::Argument* self = fn->getArg(0);
        self->setName("closure");
        if (lambda.isAsync) {
            // async 块挂起之后调用方不再持有它：协程自己持有一个引用，结束时释放
            llvm::AllocaInst* keep = createEntryAlloca(ctx, ptrTy(ctx), "closure.keep");
            b.CreateCall(runtimeFn(ctx, "vlang_retain", voidTy(ctx), { ptrTy(ctx) }), { self });
            b.CreateStore(self, keep);
            ctx.registerCleanup(keep, CleanupKind::Ref, type);
        }
        for (size_t i = 0; i < lambda.captures.size(); ++i) {
            auto* symbol = lambda.captures[i];
            symbol->addr = b.CreateStructGEP(structTy, self, static_cast<unsigned>(i + 1), symbol->name + ".captured");
            symbol->owner = self;
            if (symbol->isFuncParam) {
                llvm::AllocaInst* slot = createEntryAlloca(ctx, ptrTy(ctx), symbol->name + ".slot");
                b.CreateStore(symbol->addr, slot);
                symbol->addr = slot;
            }
        }
        if (lambda.params) {
            unsigned idx = 1;
            for (const auto& param : lambda.params->params) {
                bindParameter(*fn->getArg(idx++), lambda.bodyScope->lookupLocal(param->ident), param->type, ctx);
            }
        }
        lambda.body->codeGen(ctx);
        emitReturn(lambda, nullptr, ctx);
    }, &lambda, "<lambda>", lambda.isAsync);
    for (size_t i = 0; i < lambda.captures.size(); ++i) {
        std::tie(lambda.captures[i]->addr, lambda.captures[i]->owner) = outer[i];
    }
    if (lambda.captures.empty()) return obj;
    return trackOwned(obj, type, ctx); // 新对象带一个引用
}

// ===== 字符串 =====
// 字符串是指向 { u64 len, u64 cap, char data[] } 的引用，空串为 NULL

// 空串的载荷：NULL 引用读取长度与数据时改为读取这里
static llvm::Value* nonNullString(llvm::Value* str, CodeGenContext& ctx)
{
    const char* name = "__vlang_empty_payload";
    llvm::GlobalVariable* empty = ctx.module.getNamedGlobal(name);
    if (!empty) {
        auto* ty = llvm::StructType::get(ctx.context, { i64Ty(ctx), i64Ty(ctx), llvm::ArrayType::get(ctx.builder.getInt8Ty(), 8) });
        empty = new llvm::GlobalVariable(ctx.module, ty, true, llvm::GlobalValue::PrivateLinkage,
                                         llvm::ConstantAggregateZero::get(ty), name);
        empty->setAlignment(llvm::Align(16));
    }
    if (llvm::isa<llvm::Constant>(str) && !llvm::isa<llvm::ConstantPointerNull>(str)) return str; // 字面量
    return ctx.builder.CreateSelect(ctx.builder.CreateIsNull(str), empty, str, "str.nonnull");
}

llvm::Value* stringLen(llvm::Value* str, CodeGenContext& ctx)
{
    llvm::Value* len = ctx.builder.CreateLoad(i64Ty(ctx), nonNullString(str, ctx), "str.len64");
    return ctx.builder.CreateTrunc(len, i32Ty(ctx), "str.len");
}

llvm::Value* stringData(llvm::Value* str, CodeGenContext& ctx)
{
    return ctx.builder.CreateConstInBoundsGEP1_64(ctx.builder.getInt8Ty(), nonNullString(str, ctx), 16, "str.data");
}

// 字符串字面量：不朽的静态字符串对象，同一模块内相同内容共用一个
llvm::Constant* stringLiteral(const std::string& text, CodeGenContext& ctx)
{
    if (text.empty()) return llvm::ConstantPointerNull::get(ptrTy(ctx));
    static std::unordered_map<const llvm::Module*, std::unordered_map<std::string, llvm::Constant*>> cache;
    auto& literals = cache[&ctx.module];
    if (auto it = literals.find(text); it != literals.end()) return it->second;
    auto* bytes = llvm::ConstantDataArray::getString(ctx.context, text, true);
    auto* objTy = llvm::StructType::get(ctx.context, { i32Ty(ctx), i32Ty(ctx), ptrTy(ctx), i64Ty(ctx), i64Ty(ctx), bytes->getType() });
    auto* init = llvm::ConstantStruct::get(objTy, {
        ctx.builder.getInt32(1), ctx.builder.getInt32(1), externType(ctx, "vlang_type_string"),
        ctx.builder.getInt64(text.size()), ctx.builder.getInt64(text.size()), bytes });
    auto* global = new llvm::GlobalVariable(ctx.module, objTy, true, llvm::GlobalValue::PrivateLinkage, init, ".vstr");
    global->setAlignment(llvm::Align(16));
    global->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    return literals[text] = llvm::ConstantExpr::getInBoundsGetElementPtr(ctx.builder.getInt8Ty(), global, ctx.builder.getInt64(16));
}

llvm::Value* callStringFn(const std::string& name, std::vector<llvm::Value*> args, CodeGenContext& ctx)
{
    declareRuntime(ctx);
    std::vector<llvm::Type*> argTypes;
    for (auto* arg : args) argTypes.push_back(arg->getType());
    llvm::FunctionCallee fn = ctx.module.getFunction(name) ? llvm::FunctionCallee(ctx.module.getFunction(name))
                                                           : runtimeFn(ctx, name, ptrTy(ctx), argTypes);
    llvm::Value* str = ctx.builder.CreateCall(fn, args, "str.new");
    return trackOwned(str, TypeInfo{ SymbolKind::String, {}, 0 }, ctx);
}

llvm::Value* emitStringConcat(llvm::Value* lhs, llvm::Value* rhs, CodeGenContext& ctx)
{
    // 左侧是本语句的临时值时直接在其上追加
    if (isOwnedTemp(lhs, ctx)) {
        takeOwned(lhs, TypeInfo{ SymbolKind::String, {}, 0 }, ctx);
        return callStringFn("vlang_string_append", { lhs, rhs }, ctx);
    }
    return callStringFn("vlang_string_concat", { lhs, rhs }, ctx);
}

// ===== 容器创建 =====

llvm::Value* createContainer(const TypeInfo& type, CodeGenContext& ctx)
{
    declareRuntime(ctx);
    if (isSyncType(type)) {
        const std::string& kind = type.className;
        if (kind == "mutex" || kind == "rwlock") {
            llvm::Value* value = type.typeParams.empty() ? static_cast<llvm::Value*>(llvm::ConstantPointerNull::get(ptrTy(ctx)))
                                                         : elemDescriptor(type.typeParams[0], ctx);
            llvm::Value* obj = ctx.builder.CreateCall(ctx.module.getFunction("vlang_" + kind + "_create"), { value }, kind + ".new");
            if (!type.typeParams.empty()) {
                // 受保护的值按其类型初始化（容器自动创建）
                ctx.builder.CreateCall(ctx.module.getFunction(kind == "mutex" ? "vlang_mutex_lock" : "vlang_rwlock_lock"), { obj });
                llvm::Value* data = kind == "mutex"
                    ? ctx.builder.CreateCall(ctx.module.getFunction("vlang_mutex_value"), { obj })
                    : ctx.builder.CreateCall(ctx.module.getFunction("vlang_rwlock_value"), { obj, ctx.builder.getInt32(1) });
                emitDefaultInit(data, type.typeParams[0], ctx);
                ctx.builder.CreateCall(ctx.module.getFunction(kind == "mutex" ? "vlang_mutex_unlock" : "vlang_rwlock_unlock"), { obj });
            }
            return obj;
        }
        const std::string fn = kind == "cancel_token" ? "vlang_cancel_create" : "vlang_" + kind + "_create";
        return ctx.builder.CreateCall(ctx.module.getFunction(fn), {}, kind + ".new");
    }
    TypeInfo elem = containerElemType(type);
    std::vector<llvm::Value*> args{ elemDescriptor(elem, ctx) };
    std::string name;
    switch (type.kind) {
    case SymbolKind::Vector:  name = "vector"; break;
    case SymbolKind::Deque:   name = "deque"; break;
    case SymbolKind::Queue:   name = "queue"; break;
    case SymbolKind::Channel: name = "channel"; args.push_back(ctx.builder.getInt64(type.channelCapacity)); break;
    case SymbolKind::Map:
        name = "map";
        args.insert(args.begin(), elemDescriptor(containerKeyType(type), ctx));
        break;
    default: return llvm::ConstantPointerNull::get(ptrTy(ctx));
    }
    return ctx.builder.CreateCall(ctx.module.getFunction("vlang_" + name + "_create"), args, name + ".new");
}
