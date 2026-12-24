#include "ast.h"
#include "codegen_utils.h"
#include <algorithm>
#include <functional>
#include <set>
#include <tuple>
#include "errorReporter.h"
#include <llvm/IR/Type.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/DataLayout.h>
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
const char* const vtableFieldName = "$vtable";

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

// ===== vLang String 结构体类型 { i32 len, i8* data } =====
llvm::StructType* getVlangStringType(llvm::LLVMContext& ctx) {
    llvm::StructType* ty = llvm::StructType::getTypeByName(ctx, "__vlang_string");
    if (!ty) {
        ty = llvm::StructType::create(ctx, "__vlang_string");
        ty->setBody({
            llvm::Type::getInt32Ty(ctx),
            llvm::PointerType::get(llvm::Type::getInt8Ty(ctx), 0)
        }, false);
    }
    return ty;
}

// 确保 libc 辅助函数已声明
void ensureStringRuntimeDeclared(CodeGenContext& ctx) {
    auto* i8PtrTy = llvm::PointerType::get(llvm::Type::getInt8Ty(ctx.context), 0);
    auto* i32Ty = llvm::Type::getInt32Ty(ctx.context);
    auto* i64Ty = llvm::Type::getInt64Ty(ctx.context);

    if (!ctx.module.getFunction("malloc")) {
        ctx.module.getOrInsertFunction("malloc",
            llvm::FunctionType::get(i8PtrTy, { i64Ty }, false));
    }
    if (!ctx.module.getFunction("free")) {
        ctx.module.getOrInsertFunction("free",
            llvm::FunctionType::get(llvm::Type::getVoidTy(ctx.context), { i8PtrTy }, false));
    }
    if (!ctx.module.getFunction("strlen")) {
        ctx.module.getOrInsertFunction("strlen",
            llvm::FunctionType::get(i64Ty, { i8PtrTy }, false));
    }
    if (!ctx.module.getFunction("strcmp")) {
        ctx.module.getOrInsertFunction("strcmp",
            llvm::FunctionType::get(i32Ty, { i8PtrTy, i8PtrTy }, false));
    }
    if (!ctx.module.getFunction("memcpy")) {
        ctx.module.getOrInsertFunction("memcpy",
            llvm::FunctionType::get(i8PtrTy, { i8PtrTy, i8PtrTy, i64Ty }, false));
    }
    if (!ctx.module.getFunction("snprintf")) {
        ctx.module.getOrInsertFunction("snprintf",
            llvm::FunctionType::get(i32Ty, { i8PtrTy, i64Ty, i8PtrTy }, true));
    }

    // ===== String method runtime functions =====
    auto* i32PtrTy = llvm::PointerType::get(i32Ty, 0);

    // vlang_string_substr(data: i8*, data_len: i32, pos: i32, sub_len: i32, out_len: i32*) -> i8*
    if (!ctx.module.getFunction("vlang_string_substr")) {
        ctx.module.getOrInsertFunction("vlang_string_substr",
            llvm::FunctionType::get(i8PtrTy, { i8PtrTy, i32Ty, i32Ty, i32Ty, i32PtrTy }, false));
    }
    // vlang_string_find(haystack: i8*, h_len: i32, needle: i8*, n_len: i32) -> i32
    if (!ctx.module.getFunction("vlang_string_find")) {
        ctx.module.getOrInsertFunction("vlang_string_find",
            llvm::FunctionType::get(i32Ty, { i8PtrTy, i32Ty, i8PtrTy, i32Ty }, false));
    }
    // vlang_string_char_at(data: i8*, data_len: i32, index: i32) -> i32
    if (!ctx.module.getFunction("vlang_string_char_at")) {
        ctx.module.getOrInsertFunction("vlang_string_char_at",
            llvm::FunctionType::get(i32Ty, { i8PtrTy, i32Ty, i32Ty }, false));
    }
    // vlang_string_to_upper(data: i8*, data_len: i32, out_len: i32*) -> i8*
    if (!ctx.module.getFunction("vlang_string_to_upper")) {
        ctx.module.getOrInsertFunction("vlang_string_to_upper",
            llvm::FunctionType::get(i8PtrTy, { i8PtrTy, i32Ty, i32PtrTy }, false));
    }
    // vlang_string_to_lower(data: i8*, data_len: i32, out_len: i32*) -> i8*
    if (!ctx.module.getFunction("vlang_string_to_lower")) {
        ctx.module.getOrInsertFunction("vlang_string_to_lower",
            llvm::FunctionType::get(i8PtrTy, { i8PtrTy, i32Ty, i32PtrTy }, false));
    }
    // vlang_string_replace(data, data_len, old, old_len, new, new_len, out_len) -> i8*
    if (!ctx.module.getFunction("vlang_string_replace")) {
        ctx.module.getOrInsertFunction("vlang_string_replace",
            llvm::FunctionType::get(i8PtrTy, { i8PtrTy, i32Ty, i8PtrTy, i32Ty, i8PtrTy, i32Ty, i32PtrTy }, false));
    }
    // vlang_string_contains(haystack, h_len, needle, n_len) -> i32
    if (!ctx.module.getFunction("vlang_string_contains")) {
        ctx.module.getOrInsertFunction("vlang_string_contains",
            llvm::FunctionType::get(i32Ty, { i8PtrTy, i32Ty, i8PtrTy, i32Ty }, false));
    }
    // vlang_readln(out_len: i32*) -> i8*
    if (!ctx.module.getFunction("vlang_readln")) {
        ctx.module.getOrInsertFunction("vlang_readln",
            llvm::FunctionType::get(i8PtrTy, { i32PtrTy }, false));
    }
}

// ===== 内部工具函数 =====
static llvm::Type* wrapPointer(llvm::Type* base, int pointerLevel)
{
    for (int i = 0; i < pointerLevel; ++i) {
        base = llvm::PointerType::get(base, 0);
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

static llvm::Type* scalarLLVMType(const TypeInfo& typeInfo, llvm::LLVMContext& ctx)
{
    if (typeInfo.kind == SymbolKind::Float || typeInfo.isFloat) {
        return typeInfo.floatBits == 64 ? llvm::Type::getDoubleTy(ctx) : llvm::Type::getFloatTy(ctx);
    }
    return llvm::Type::getIntNTy(ctx, typeInfo.intBits);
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
    } else if (typeInfo.kind == SymbolKind::Array) {
        auto* arrayType = buildArrayType(scalarType, typeInfo.dims);
        baseType = decayArrayToPointer ? llvm::PointerType::get(arrayType, 0) : arrayType;
    } else if (typeInfo.kind == SymbolKind::Pointer) {
        baseType = scalarType;
    } else if (typeInfo.kind == SymbolKind::Class) {
        baseType = classStruct(typeInfo, ctx);
    } else if (typeInfo.kind == SymbolKind::String) {
        baseType = getVlangStringType(ctx);
    } else if (typeInfo.kind == SymbolKind::Vector || typeInfo.kind == SymbolKind::Map
            || typeInfo.kind == SymbolKind::Deque  || typeInfo.kind == SymbolKind::Queue
            || typeInfo.kind == SymbolKind::Channel) {
        // 容器类型在 IR 层是不透明指针 (i8*)
        baseType = llvm::PointerType::get(llvm::Type::getInt8Ty(ctx), 0);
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
        baseType = buildArrayType(scalarType, typeInfo.dims);
    } else if (typeInfo.kind == SymbolKind::Class) {
        baseType = classStruct(typeInfo, ctx);
    } else if (typeInfo.kind == SymbolKind::String) {
        baseType = getVlangStringType(ctx);
    } else if (typeInfo.kind == SymbolKind::Vector || typeInfo.kind == SymbolKind::Map
            || typeInfo.kind == SymbolKind::Deque  || typeInfo.kind == SymbolKind::Queue
            || typeInfo.kind == SymbolKind::Channel) {
        baseType = llvm::PointerType::get(llvm::Type::getInt8Ty(ctx), 0);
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
    return castValueToType(value, targetType, ctx);
}

TypeInfo evaluateExprType(const Expr* expr)
{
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
    if (dynamic_cast<const BoolExpr*>(expr)) {
        TypeInfo type{ SymbolKind::Int, {}, 0 };
        type.intBits = 1;
        return type;
    }
    if (auto tuple = dynamic_cast<const TupleExpr*>(expr)) return tuple->type;
    if (auto tryExpr = dynamic_cast<const TryExpr*>(expr)) return tryExpr->type;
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
        return isFuncValueType(callee) ? callee.typeParams[0] : TypeInfo{};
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
        if (methodCall->function) return methodCall->function->returnType;
        if (methodCall->fieldCallee) return evaluateExprType(methodCall->fieldCallee.get()).typeParams[0];
        TypeInfo targetType = evaluateExprType(methodCall->target.get());
        // 容器方法返回类型：取元素的方法返回元素类型，keys 返回 vector<K>，其余为 int / bool
        if (isContainerType(targetType)) {
            static const std::set<std::string> elemMethods{
                "get", "pop", "front", "back", "pop_front", "pop_back", "recv" };
            const std::string& mname = methodCall->method->ident;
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
        if (targetType.kind == SymbolKind::String) {
            const std::string& mname = methodCall->method->ident;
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
        auto retIt = classMethodReturnTypes.find(targetType.className);
        if (retIt != classMethodReturnTypes.end()) {
            auto mit = retIt->second.find(methodCall->method->ident);
            if (mit != retIt->second.end()) return mit->second;
        }
        return TypeInfo{ SymbolKind::Int, {}, 0 };
    }
    if (auto funcCall = dynamic_cast<const FuncCallExpr*>(expr)) {
        if (SymbolInfo* sym = identSymbol(funcCall->name.get())) {
            if (sym->kind == SymbolKind::Function) return sym->returnType;
            TypeInfo callee = typeInfoFromSymbol(sym);
            if (isFuncValueType(callee)) return callee.typeParams[0];
        }
    }
    return TypeInfo{ SymbolKind::Int, {}, 0 };
}

// ===== 容器运行时支持 =====

void ensureContainerRuntimeDeclared(CodeGenContext& ctx)
{
    auto* voidTy = llvm::Type::getVoidTy(ctx.context);
    auto* i8PtrTy = llvm::PointerType::get(llvm::Type::getInt8Ty(ctx.context), 0);
    auto* i32Ty = llvm::Type::getInt32Ty(ctx.context);
    auto* i64Ty = llvm::Type::getInt64Ty(ctx.context);

    // Vector API
    if (!ctx.module.getFunction("vlang_vector_create")) {
        ctx.module.getOrInsertFunction("vlang_vector_create",
            llvm::FunctionType::get(i8PtrTy, {i64Ty}, false));
    }
    if (!ctx.module.getFunction("vlang_vector_destroy")) {
        ctx.module.getOrInsertFunction("vlang_vector_destroy",
            llvm::FunctionType::get(voidTy, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_vector_push")) {
        ctx.module.getOrInsertFunction("vlang_vector_push",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_vector_pop")) {
        ctx.module.getOrInsertFunction("vlang_vector_pop",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_vector_get")) {
        ctx.module.getOrInsertFunction("vlang_vector_get",
            llvm::FunctionType::get(i8PtrTy, {i8PtrTy, i64Ty}, false));
    }
    if (!ctx.module.getFunction("vlang_vector_set")) {
        ctx.module.getOrInsertFunction("vlang_vector_set",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i64Ty, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_vector_len")) {
        ctx.module.getOrInsertFunction("vlang_vector_len",
            llvm::FunctionType::get(i64Ty, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_vector_create_n")) {
        ctx.module.getOrInsertFunction("vlang_vector_create_n",
            llvm::FunctionType::get(i8PtrTy, {i64Ty, i64Ty, i32Ty}, false));
    }
    if (!ctx.module.getFunction("vlang_vector_create_fill")) {
        ctx.module.getOrInsertFunction("vlang_vector_create_fill",
            llvm::FunctionType::get(i8PtrTy, {i64Ty, i64Ty, i8PtrTy, i32Ty}, false));
    }
    if (!ctx.module.getFunction("vlang_vector_cap")) {
        ctx.module.getOrInsertFunction("vlang_vector_cap",
            llvm::FunctionType::get(i64Ty, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_vector_empty")) {
        ctx.module.getOrInsertFunction("vlang_vector_empty",
            llvm::FunctionType::get(i32Ty, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_vector_reserve")) {
        ctx.module.getOrInsertFunction("vlang_vector_reserve",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i64Ty}, false));
    }
    if (!ctx.module.getFunction("vlang_vector_resize")) {
        ctx.module.getOrInsertFunction("vlang_vector_resize",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i64Ty, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_vector_clear")) {
        ctx.module.getOrInsertFunction("vlang_vector_clear",
            llvm::FunctionType::get(voidTy, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_vector_front")) {
        ctx.module.getOrInsertFunction("vlang_vector_front",
            llvm::FunctionType::get(i8PtrTy, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_vector_back")) {
        ctx.module.getOrInsertFunction("vlang_vector_back",
            llvm::FunctionType::get(i8PtrTy, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_vector_insert")) {
        ctx.module.getOrInsertFunction("vlang_vector_insert",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i64Ty, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_vector_erase")) {
        ctx.module.getOrInsertFunction("vlang_vector_erase",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i64Ty}, false));
    }

    // Map API
    if (!ctx.module.getFunction("vlang_map_create")) {
        ctx.module.getOrInsertFunction("vlang_map_create",
            llvm::FunctionType::get(i8PtrTy, {i64Ty, i64Ty, i32Ty}, false));
    }
    if (!ctx.module.getFunction("vlang_map_destroy")) {
        ctx.module.getOrInsertFunction("vlang_map_destroy",
            llvm::FunctionType::get(voidTy, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_map_set")) {
        ctx.module.getOrInsertFunction("vlang_map_set",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i8PtrTy, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_map_get")) {
        ctx.module.getOrInsertFunction("vlang_map_get",
            llvm::FunctionType::get(i8PtrTy, {i8PtrTy, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_map_contains")) {
        ctx.module.getOrInsertFunction("vlang_map_contains",
            llvm::FunctionType::get(i32Ty, {i8PtrTy, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_map_erase")) {
        ctx.module.getOrInsertFunction("vlang_map_erase",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_map_len")) {
        ctx.module.getOrInsertFunction("vlang_map_len",
            llvm::FunctionType::get(i64Ty, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_map_empty")) {
        ctx.module.getOrInsertFunction("vlang_map_empty",
            llvm::FunctionType::get(i32Ty, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_map_reserve")) {
        ctx.module.getOrInsertFunction("vlang_map_reserve",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i64Ty}, false));
    }
    if (!ctx.module.getFunction("vlang_map_clear")) {
        ctx.module.getOrInsertFunction("vlang_map_clear",
            llvm::FunctionType::get(voidTy, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_map_keys")) {
        ctx.module.getOrInsertFunction("vlang_map_keys",
            llvm::FunctionType::get(i8PtrTy, {i8PtrTy}, false));
    }

    // Deque API
    if (!ctx.module.getFunction("vlang_deque_create")) {
        ctx.module.getOrInsertFunction("vlang_deque_create",
            llvm::FunctionType::get(i8PtrTy, {i64Ty}, false));
    }
    if (!ctx.module.getFunction("vlang_deque_destroy")) {
        ctx.module.getOrInsertFunction("vlang_deque_destroy",
            llvm::FunctionType::get(voidTy, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_deque_push_front")) {
        ctx.module.getOrInsertFunction("vlang_deque_push_front",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_deque_push_back")) {
        ctx.module.getOrInsertFunction("vlang_deque_push_back",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_deque_pop_front")) {
        ctx.module.getOrInsertFunction("vlang_deque_pop_front",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_deque_pop_back")) {
        ctx.module.getOrInsertFunction("vlang_deque_pop_back",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_deque_get")) {
        ctx.module.getOrInsertFunction("vlang_deque_get",
            llvm::FunctionType::get(i8PtrTy, {i8PtrTy, i64Ty}, false));
    }
    if (!ctx.module.getFunction("vlang_deque_set")) {
        ctx.module.getOrInsertFunction("vlang_deque_set",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i64Ty, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_deque_front")) {
        ctx.module.getOrInsertFunction("vlang_deque_front",
            llvm::FunctionType::get(i8PtrTy, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_deque_back")) {
        ctx.module.getOrInsertFunction("vlang_deque_back",
            llvm::FunctionType::get(i8PtrTy, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_deque_len")) {
        ctx.module.getOrInsertFunction("vlang_deque_len",
            llvm::FunctionType::get(i64Ty, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_deque_create_n")) {
        ctx.module.getOrInsertFunction("vlang_deque_create_n",
            llvm::FunctionType::get(i8PtrTy, {i64Ty, i64Ty, i32Ty}, false));
    }
    if (!ctx.module.getFunction("vlang_deque_create_fill")) {
        ctx.module.getOrInsertFunction("vlang_deque_create_fill",
            llvm::FunctionType::get(i8PtrTy, {i64Ty, i64Ty, i8PtrTy, i32Ty}, false));
    }
    if (!ctx.module.getFunction("vlang_deque_cap")) {
        ctx.module.getOrInsertFunction("vlang_deque_cap",
            llvm::FunctionType::get(i64Ty, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_deque_empty")) {
        ctx.module.getOrInsertFunction("vlang_deque_empty",
            llvm::FunctionType::get(i32Ty, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_deque_reserve")) {
        ctx.module.getOrInsertFunction("vlang_deque_reserve",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i64Ty}, false));
    }
    if (!ctx.module.getFunction("vlang_deque_resize")) {
        ctx.module.getOrInsertFunction("vlang_deque_resize",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i64Ty, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_deque_clear")) {
        ctx.module.getOrInsertFunction("vlang_deque_clear",
            llvm::FunctionType::get(voidTy, {i8PtrTy}, false));
    }

    // Queue API
    if (!ctx.module.getFunction("vlang_queue_create")) {
        ctx.module.getOrInsertFunction("vlang_queue_create",
            llvm::FunctionType::get(i8PtrTy, {i64Ty}, false));
    }
    if (!ctx.module.getFunction("vlang_queue_destroy")) {
        ctx.module.getOrInsertFunction("vlang_queue_destroy",
            llvm::FunctionType::get(voidTy, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_queue_push")) {
        ctx.module.getOrInsertFunction("vlang_queue_push",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_queue_pop")) {
        ctx.module.getOrInsertFunction("vlang_queue_pop",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_queue_front")) {
        ctx.module.getOrInsertFunction("vlang_queue_front",
            llvm::FunctionType::get(i8PtrTy, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_queue_back")) {
        ctx.module.getOrInsertFunction("vlang_queue_back",
            llvm::FunctionType::get(i8PtrTy, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_queue_len")) {
        ctx.module.getOrInsertFunction("vlang_queue_len",
            llvm::FunctionType::get(i64Ty, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_queue_cap")) {
        ctx.module.getOrInsertFunction("vlang_queue_cap",
            llvm::FunctionType::get(i64Ty, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_queue_empty")) {
        ctx.module.getOrInsertFunction("vlang_queue_empty",
            llvm::FunctionType::get(i32Ty, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_queue_reserve")) {
        ctx.module.getOrInsertFunction("vlang_queue_reserve",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i64Ty}, false));
    }
    if (!ctx.module.getFunction("vlang_queue_clear")) {
        ctx.module.getOrInsertFunction("vlang_queue_clear",
            llvm::FunctionType::get(voidTy, {i8PtrTy}, false));
    }

    // Channel API
    if (!ctx.module.getFunction("vlang_channel_create")) {
        ctx.module.getOrInsertFunction("vlang_channel_create",
            llvm::FunctionType::get(i8PtrTy, {i64Ty, i64Ty}, false));
    }
    if (!ctx.module.getFunction("vlang_channel_destroy")) {
        ctx.module.getOrInsertFunction("vlang_channel_destroy",
            llvm::FunctionType::get(voidTy, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_channel_send")) {
        ctx.module.getOrInsertFunction("vlang_channel_send",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_channel_recv")) {
        ctx.module.getOrInsertFunction("vlang_channel_recv",
            llvm::FunctionType::get(voidTy, {i8PtrTy, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_channel_len")) {
        ctx.module.getOrInsertFunction("vlang_channel_len",
            llvm::FunctionType::get(i64Ty, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_channel_cap")) {
        ctx.module.getOrInsertFunction("vlang_channel_cap",
            llvm::FunctionType::get(i64Ty, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_channel_empty")) {
        ctx.module.getOrInsertFunction("vlang_channel_empty",
            llvm::FunctionType::get(i32Ty, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_channel_close")) {
        ctx.module.getOrInsertFunction("vlang_channel_close",
            llvm::FunctionType::get(voidTy, {i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_channel_recv_ok")) {
        ctx.module.getOrInsertFunction("vlang_channel_recv_ok",
            llvm::FunctionType::get(llvm::Type::getInt32Ty(ctx.context), {i8PtrTy, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_channel_closed")) {
        ctx.module.getOrInsertFunction("vlang_channel_closed",
            llvm::FunctionType::get(llvm::Type::getInt32Ty(ctx.context), {i8PtrTy}, false));
    }
    // non-blocking try_send / try_recv for select
    if (!ctx.module.getFunction("vlang_channel_try_send")) {
        ctx.module.getOrInsertFunction("vlang_channel_try_send",
            llvm::FunctionType::get(llvm::Type::getInt32Ty(ctx.context), {i8PtrTy, i8PtrTy}, false));
    }
    if (!ctx.module.getFunction("vlang_channel_try_recv")) {
        ctx.module.getOrInsertFunction("vlang_channel_try_recv",
            llvm::FunctionType::get(llvm::Type::getInt32Ty(ctx.context), {i8PtrTy, i8PtrTy}, false));
    }
}

uint64_t getTypeAllocSize(const TypeInfo& typeInfo, CodeGenContext& ctx)
{
    llvm::Type* ty = typeInfoToLLVMValueType(typeInfo, ctx.context);
    if (!ty) return 4; // fallback to i32
    return ctx.module.getDataLayout().getTypeAllocSize(ty);
}

int32_t getMapKeyTypeTag(const TypeInfo& keyType)
{
    if (keyType.pointerLevel > 0) return 3;            // VLANG_KEY_PTR
    if (keyType.kind == SymbolKind::Int) return 0;   // VLANG_KEY_INT
    if (keyType.kind == SymbolKind::Float) return 1;  // VLANG_KEY_FLOAT
    if (keyType.kind == SymbolKind::String) return 2;  // VLANG_KEY_STRING
    return 4;                                          // VLANG_KEY_OTHER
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

// ===== GC 运行时支持 =====

void ensureGCRuntimeDeclared(CodeGenContext& ctx)
{
    auto* voidTy  = llvm::Type::getVoidTy(ctx.context);
    auto* i8PtrTy = llvm::PointerType::get(llvm::Type::getInt8Ty(ctx.context), 0);
    auto* i64Ty   = llvm::Type::getInt64Ty(ctx.context);
    // void** 即 i8** → 用 i8PtrTy 的指针
    auto* i8PtrPtrTy = llvm::PointerType::get(i8PtrTy, 0);

    // vlang_gc_init(void)
    if (!ctx.module.getFunction("vlang_gc_init")) {
        ctx.module.getOrInsertFunction("vlang_gc_init",
            llvm::FunctionType::get(voidTy, {}, false));
    }
    // vlang_gc_shutdown(void)
    if (!ctx.module.getFunction("vlang_gc_shutdown")) {
        ctx.module.getOrInsertFunction("vlang_gc_shutdown",
            llvm::FunctionType::get(voidTy, {}, false));
    }
    // vlang_gc_alloc(size, scan_fn, dtor_fn) → i8*
    if (!ctx.module.getFunction("vlang_gc_alloc")) {
        ctx.module.getOrInsertFunction("vlang_gc_alloc",
            llvm::FunctionType::get(i8PtrTy, {i64Ty, i8PtrTy, i8PtrTy}, false));
    }
    // vlang_gc_add_root(void** root)
    if (!ctx.module.getFunction("vlang_gc_add_root")) {
        ctx.module.getOrInsertFunction("vlang_gc_add_root",
            llvm::FunctionType::get(voidTy, {i8PtrPtrTy}, false));
    }
    // vlang_gc_remove_root(void** root)
    if (!ctx.module.getFunction("vlang_gc_remove_root")) {
        ctx.module.getOrInsertFunction("vlang_gc_remove_root",
            llvm::FunctionType::get(voidTy, {i8PtrPtrTy}, false));
    }
    // vlang_gc_collect(void)
    if (!ctx.module.getFunction("vlang_gc_collect")) {
        ctx.module.getOrInsertFunction("vlang_gc_collect",
            llvm::FunctionType::get(voidTy, {}, false));
    }
    // vlang_gc_free(i8*)
    if (!ctx.module.getFunction("vlang_gc_free")) {
        ctx.module.getOrInsertFunction("vlang_gc_free",
            llvm::FunctionType::get(voidTy, {i8PtrTy}, false));
    }
    // vlang_gc_write_barrier(i8*) — 写屏障
    if (!ctx.module.getFunction("vlang_gc_write_barrier")) {
        ctx.module.getOrInsertFunction("vlang_gc_write_barrier",
            llvm::FunctionType::get(voidTy, {i8PtrTy}, false));
    }

    // ===== 线程安全根栈函数 =====
    // vlang_gc_root_push(i8**)
    if (!ctx.module.getFunction("vlang_gc_root_push")) {
        ctx.module.getOrInsertFunction("vlang_gc_root_push",
            llvm::FunctionType::get(voidTy, {i8PtrPtrTy}, false));
    }
    // vlang_gc_root_pop(void)
    if (!ctx.module.getFunction("vlang_gc_root_pop")) {
        ctx.module.getOrInsertFunction("vlang_gc_root_pop",
            llvm::FunctionType::get(voidTy, {}, false));
    }
    // vlang_gc_thread_init(void)
    if (!ctx.module.getFunction("vlang_gc_thread_init")) {
        ctx.module.getOrInsertFunction("vlang_gc_thread_init",
            llvm::FunctionType::get(voidTy, {}, false));
    }
    // vlang_gc_thread_fini(void)
    if (!ctx.module.getFunction("vlang_gc_thread_fini")) {
        ctx.module.getOrInsertFunction("vlang_gc_thread_fini",
            llvm::FunctionType::get(voidTy, {}, false));
    }

    // ===== GC 监测函数 =====
    auto* i32Ty = llvm::Type::getInt32Ty(ctx.context);
    // vlang_gc_count() → i32
    if (!ctx.module.getFunction("vlang_gc_count")) {
        ctx.module.getOrInsertFunction("vlang_gc_count",
            llvm::FunctionType::get(i32Ty, {}, false));
    }
    // vlang_gc_bytes() → i64
    if (!ctx.module.getFunction("vlang_gc_bytes")) {
        ctx.module.getOrInsertFunction("vlang_gc_bytes",
            llvm::FunctionType::get(i64Ty, {}, false));
    }
    // vlang_gc_threshold() → i64
    if (!ctx.module.getFunction("vlang_gc_threshold")) {
        ctx.module.getOrInsertFunction("vlang_gc_threshold",
            llvm::FunctionType::get(i64Ty, {}, false));
    }
    // vlang_gc_set_threshold(i64)
    if (!ctx.module.getFunction("vlang_gc_set_threshold")) {
        ctx.module.getOrInsertFunction("vlang_gc_set_threshold",
            llvm::FunctionType::get(voidTy, {i64Ty}, false));
    }
    // vlang_gc_total_allocs() → i64
    if (!ctx.module.getFunction("vlang_gc_total_allocs")) {
        ctx.module.getOrInsertFunction("vlang_gc_total_allocs",
            llvm::FunctionType::get(i64Ty, {}, false));
    }
    // vlang_gc_total_collections() → i64
    if (!ctx.module.getFunction("vlang_gc_total_collections")) {
        ctx.module.getOrInsertFunction("vlang_gc_total_collections",
            llvm::FunctionType::get(i64Ty, {}, false));
    }
    // vlang_gc_total_freed() → i64
    if (!ctx.module.getFunction("vlang_gc_total_freed")) {
        ctx.module.getOrInsertFunction("vlang_gc_total_freed",
            llvm::FunctionType::get(i64Ty, {}, false));
    }
    // vlang_gc_stats(void)
    if (!ctx.module.getFunction("vlang_gc_stats")) {
        ctx.module.getOrInsertFunction("vlang_gc_stats",
            llvm::FunctionType::get(voidTy, {}, false));
    }
    // vlang_gc_pause(void)
    if (!ctx.module.getFunction("vlang_gc_pause")) {
        ctx.module.getOrInsertFunction("vlang_gc_pause",
            llvm::FunctionType::get(voidTy, {}, false));
    }
    // vlang_gc_resume(void)
    if (!ctx.module.getFunction("vlang_gc_resume")) {
        ctx.module.getOrInsertFunction("vlang_gc_resume",
            llvm::FunctionType::get(voidTy, {}, false));
    }

    // ===== Clock API =====
    auto* floatTy = llvm::Type::getFloatTy(ctx.context);
    // vlang_clock_ms() → float
    if (!ctx.module.getFunction("vlang_clock_ms")) {
        ctx.module.getOrInsertFunction("vlang_clock_ms",
            llvm::FunctionType::get(floatTy, {}, false));
    }

    // vlang_sleep_ms(i32) → void
    if (!ctx.module.getFunction("vlang_sleep_ms")) {
        ctx.module.getOrInsertFunction("vlang_sleep_ms",
            llvm::FunctionType::get(voidTy, {i32Ty}, false));
    }

    // vlang_rand() → i32
    if (!ctx.module.getFunction("vlang_rand")) {
        ctx.module.getOrInsertFunction("vlang_rand",
            llvm::FunctionType::get(i32Ty, {}, false));
    }

    // vlang_srand(i32) → void
    if (!ctx.module.getFunction("vlang_srand")) {
        ctx.module.getOrInsertFunction("vlang_srand",
            llvm::FunctionType::get(voidTy, {i32Ty}, false));
    }

    // ===== Networking API =====

    // ===== OS & Filesystem 运行时函数 (import os;) =====
    if (!ctx.module.getFunction("vlang_os_init_args")) {
        ctx.module.getOrInsertFunction("vlang_os_init_args",
            llvm::FunctionType::get(voidTy, {i32Ty, i8PtrPtrTy}, false));
    }
}

// ===== 根栈 push（通过函数调用，线程安全） =====
void emitInlineRootPush(llvm::Value* allocaAddr, CodeGenContext& ctx)
{
    ensureGCRuntimeDeclared(ctx);
    auto* i8PtrTy = llvm::PointerType::get(llvm::Type::getInt8Ty(ctx.context), 0);

    // cast alloca 地址为 i8**
    auto* i8PtrPtrTy = llvm::PointerType::get(i8PtrTy, 0);
    llvm::Value* castedAddr = ctx.builder.CreateBitCast(allocaAddr, i8PtrPtrTy, "gc.root.cast");

    // call vlang_gc_root_push(castedAddr)
    auto* pushFn = ctx.module.getFunction("vlang_gc_root_push");
    ctx.builder.CreateCall(pushFn, {castedAddr});
}

// ===== 根栈 pop（通过函数调用，线程安全） =====
void emitInlineRootPop(CodeGenContext& ctx)
{
    ensureGCRuntimeDeclared(ctx);

    // call vlang_gc_root_pop()
    auto* popFn = ctx.module.getFunction("vlang_gc_root_pop");
    ctx.builder.CreateCall(popFn, {});
}

// ===== 函数级状态 =====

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

void emitFunctionBody(CodeGenContext& ctx, llvm::Function* function, const TypeInfo& returnType,
                      const std::function<void()>& body)
{
    FunctionScope scope(ctx);
    ctx.currentFunction = function;
    ctx.builder.SetInsertPoint(llvm::BasicBlock::Create(ctx.context, "entry", function));
    ctx.returnBlock = llvm::BasicBlock::Create(ctx.context, "return");
    ctx.returnType = returnType;
    llvm::Type* retTy = function->getReturnType();
    if (!retTy->isVoidTy()) {
        ctx.retAlloca = createEntryAlloca(ctx, retTy, "retval");
        ctx.builder.CreateStore(llvm::Constant::getNullValue(retTy), ctx.retAlloca);
    }

    ctx.pushCleanupScope();
    body();
    ctx.builder.CreateUnreachable(); // emitReturn 之后的块

    ctx.returnBlock->insertInto(function);
    ctx.builder.SetInsertPoint(ctx.returnBlock);
    if (ctx.retAlloca) ctx.builder.CreateRet(ctx.builder.CreateLoad(retTy, ctx.retAlloca, "retval.load"));
    else ctx.builder.CreateRetVoid();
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

bool isGCPointerType(const TypeInfo& type)
{
    return type.pointerLevel > 0 && (type.kind == SymbolKind::Class || type.kind == SymbolKind::Pointer);
}

static bool anyField(const std::string& className, const std::function<bool(const TypeInfo&)>& pred)
{
    auto it = classFieldLayouts.find(className);
    if (it == classFieldLayouts.end()) return false;
    return std::any_of(it->second.begin(), it->second.end(), [&](const auto& field) {
        return isClassValueType(field.second) ? anyField(field.second.className, pred) : pred(field.second);
    });
}

bool ownsResource(const TypeInfo& type)
{
    if (isStringType(type) || isContainerType(type)) return true;
    return isClassValueType(type) && anyField(type.className, ownsResource);
}

static CleanupKind ownedKind(const TypeInfo& type)
{
    if (isStringType(type)) return CleanupKind::String;
    return isContainerType(type) ? CleanupKind::Container : CleanupKind::ClassValue;
}

// ===== 类字段操作 =====
// 每个类按需生成若干内部函数，逐字段处理其持有的资源

enum class FieldOp {
    InitHeap,   // 堆对象：创建容器字段
    InitLocal,  // 局部变量：创建容器字段
    DropHeap,   // 释放字段资源并清零
    DropLocal,
    Copy,       // 按位复制之后：把借用的字段变为独立副本
    Adopt,      // 值存入堆对象之后：移交容器引用并执行写屏障
    Scan,       // GC 扫描
};

// className 按值传递：实参可能来自 ctx.returnType，进入 FunctionScope 后会被移走
static llvm::Function* getFieldFn(CodeGenContext& ctx, const std::string className, FieldOp op)
{
    static const char* const prefixes[] = {
        "__vlang_init_heap.", "__vlang_init_local.", "__vlang_drop_heap.", "__vlang_drop_local.",
        "__vlang_copy.", "__vlang_adopt.", "__gc_scan_" };

    auto needed = [op](const TypeInfo& type) {
        switch (op) {
        case FieldOp::InitHeap: case FieldOp::InitLocal: return isContainerType(type) || type.className == vtableFieldName;
        case FieldOp::DropHeap: case FieldOp::DropLocal: case FieldOp::Copy: return ownsResource(type);
        case FieldOp::Adopt: case FieldOp::Scan: return isContainerType(type) || type.pointerLevel > 0;
        }
        return false;
    };
    if (!anyField(className, needed)) return nullptr;

    std::string name = prefixes[static_cast<int>(op)] + className;
    if (auto* existing = ctx.module.getFunction(name)) return existing;

    auto* fn = llvm::Function::Create(
        llvm::FunctionType::get(voidTy(ctx), { ptrTy(ctx), ptrTy(ctx) }, false),
        llvm::Function::InternalLinkage, name, ctx.module);
    llvm::Value* obj = fn->getArg(0);
    llvm::Value* markFn = fn->getArg(1); // 仅 Scan 使用

    FunctionScope scope(ctx);
    auto& b = ctx.builder;
    b.SetInsertPoint(llvm::BasicBlock::Create(ctx.context, "entry", fn));

    auto call = [&](const char* fnName, llvm::Value* arg) {
        b.CreateCall(runtimeFn(ctx, fnName, voidTy(ctx), { ptrTy(ctx) }), { arg });
    };
    bool heap = op == FieldOp::InitHeap || op == FieldOp::DropHeap;
    const auto& layout = classFieldLayouts[className];
    for (size_t i = 0; i < layout.size(); ++i) {
        const TypeInfo& type = layout[i].second;
        llvm::Value* addr = b.CreateStructGEP(classStructTypes[className], obj, static_cast<unsigned>(i), layout[i].first);
        if (isClassValueType(type)) {
            if (auto* nested = getFieldFn(ctx, type.className, op)) b.CreateCall(nested, { addr, markFn });
        } else if (needed(type)) {
            if (type.className == vtableFieldName) {
                b.CreateStore(getVTable(className, ctx), addr);
            } else if (op == FieldOp::InitHeap || op == FieldOp::InitLocal) {
                llvm::Value* container = createContainer(type, ctx);
                if (heap) call("vlang_container_enter_heap", container);
                b.CreateStore(container, addr);
            } else if (isStringType(type)) {
                llvm::Value* str = b.CreateLoad(getVlangStringType(ctx.context), addr);
                if (op == FieldOp::Copy) {
                    b.CreateStore(emitStringDeepCopy(str, ctx), addr);
                } else {
                    b.CreateStore(llvm::Constant::getNullValue(str->getType()), addr);
                    call("free", b.CreateExtractValue(str, 1));
                }
            } else {
                llvm::Value* ptr = b.CreateLoad(ptrTy(ctx), addr);
                if (op == FieldOp::Scan) {
                    if (isContainerType(type)) {
                        b.CreateCall(runtimeFn(ctx, "vlang_container_trace", voidTy(ctx), { ptrTy(ctx), ptrTy(ctx) }), { ptr, markFn });
                    } else {
                        b.CreateCall(llvm::FunctionType::get(voidTy(ctx), { ptrTy(ctx) }, false), markFn, { ptr });
                    }
                } else if (op == FieldOp::Adopt) {
                    call(isContainerType(type) ? "vlang_container_enter_heap" : "vlang_gc_write_barrier", ptr);
                } else if (op == FieldOp::Copy) {
                    call("vlang_container_retain", ptr);
                } else {
                    b.CreateStore(llvm::ConstantPointerNull::get(ptrTy(ctx)), addr);
                    call(heap ? "vlang_container_leave_heap" : "vlang_container_release", ptr);
                }
            }
        }
    }
    b.CreateRetVoid();
    return fn;
}

static void callFieldFn(CodeGenContext& ctx, const std::string& className, FieldOp op, llvm::Value* addr)
{
    if (auto* fn = getFieldFn(ctx, className, op)) {
        ctx.builder.CreateCall(fn, { addr, llvm::ConstantPointerNull::get(ptrTy(ctx)) });
    }
}

void emitInitHeapFields(llvm::Value* obj, const std::string& className, CodeGenContext& ctx)
{
    callFieldFn(ctx, className, FieldOp::InitHeap, obj);
}

llvm::Constant* getClassScanFn(const std::string& className, CodeGenContext& ctx)
{
    if (auto* fn = getFieldFn(ctx, className, FieldOp::Scan)) return fn;
    return llvm::ConstantPointerNull::get(ptrTy(ctx));
}

llvm::Constant* getClassFinalizer(const std::string& className, CodeGenContext& ctx)
{
    // 析构函数由子类到父类依次执行，之后再释放字段资源
    std::vector<llvm::Function*> dtors;
    for (std::string name = className;;) {
        if (auto* dtor = ctx.module.getFunction(buildDtorName(name))) dtors.push_back(dtor);
        auto base = classBases.find(name);
        if (base == classBases.end()) break;
        name = base->second;
    }
    llvm::Function* drop = getFieldFn(ctx, className, FieldOp::DropHeap);
    if (dtors.empty() && !drop) return llvm::ConstantPointerNull::get(ptrTy(ctx));
    if (dtors.size() == 1 && !drop) return dtors[0];

    std::string name = "__vlang_finalize." + className;
    if (auto* existing = ctx.module.getFunction(name)) return existing;
    auto* fn = llvm::Function::Create(llvm::FunctionType::get(voidTy(ctx), { ptrTy(ctx) }, false),
                                      llvm::Function::InternalLinkage, name, ctx.module);
    FunctionScope scope(ctx);
    ctx.builder.SetInsertPoint(llvm::BasicBlock::Create(ctx.context, "entry", fn));
    for (auto* dtor : dtors) ctx.builder.CreateCall(dtor, { fn->getArg(0) });
    if (drop) ctx.builder.CreateCall(drop, { fn->getArg(0), llvm::ConstantPointerNull::get(ptrTy(ctx)) });
    ctx.builder.CreateRetVoid();
    return fn;
}

// ===== 虚表 =====
// 布局为 { 反射信息, 方法... }。方法顺序与 classMethodNames 一致，子类以父类的方法开头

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
    return llvm::StructType::get(ctx.context, { getVlangStringType(ctx.context), i32, ptrTy(ctx), i32, ptrTy(ctx) });
}

llvm::Constant* getVTable(const std::string& className, CodeGenContext& ctx)
{
    const std::string name = "__vlang_vtable." + className;
    if (auto* existing = ctx.module.getNamedGlobal(name)) return existing;

    auto* null = llvm::ConstantPointerNull::get(ptrTy(ctx));
    auto table = [&](const std::string& tableName) -> llvm::Constant* {
        auto* global = ctx.module.getNamedGlobal(tableName);
        return global ? static_cast<llvm::Constant*>(global) : null;
    };
    auto* text = llvm::ConstantDataArray::getString(ctx.context, className, true);
    auto* textGlobal = new llvm::GlobalVariable(ctx.module, text->getType(), true,
                                                llvm::GlobalValue::PrivateLinkage, text, ".class_name");
    const auto& methods = classMethodNames[className];
    auto* info = llvm::ConstantStruct::get(classInfoType(ctx), {
        llvm::ConstantStruct::get(getVlangStringType(ctx.context),
                                  { ctx.builder.getInt32(static_cast<uint32_t>(className.size())), textGlobal }),
        ctx.builder.getInt32(static_cast<uint32_t>(classFieldLayouts[className].size() - 1)), // 不含虚表指针
        table("__vlang_reflect_fields_" + className),
        ctx.builder.getInt32(static_cast<uint32_t>(methods.size())),
        table("__vlang_reflect_methods_" + className) });
    std::vector<llvm::Constant*> slots{ new llvm::GlobalVariable(
        ctx.module, info->getType(), true, llvm::GlobalValue::PrivateLinkage, info, "__vlang_class_info." + className) };
    for (const auto& method : methods) {
        auto* fn = ctx.module.getFunction(classMethodImpls[className][method]);
        slots.push_back(fn ? static_cast<llvm::Constant*>(fn) : null);
    }
    auto* type = llvm::ArrayType::get(ptrTy(ctx), slots.size());
    return new llvm::GlobalVariable(ctx.module, type, true, llvm::GlobalValue::InternalLinkage,
                                    llvm::ConstantArray::get(type, slots), name);
}

llvm::Value* emitVTable(llvm::Value* obj, const std::string& staticClass, bool checkNil, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    llvm::Constant* fallback = getVTable(staticClass, ctx);
    // 虚表指针位于对象起始处；容器补入的全零实例没有虚表指针，按静态类型处理
    auto load = [&] {
        llvm::Value* vtable = b.CreateLoad(ptrTy(ctx), obj, "vtable");
        return b.CreateSelect(b.CreateIsNull(vtable), fallback, vtable);
    };
    if (!checkNil) return load();
    llvm::BasicBlock* entry = b.GetInsertBlock();
    auto* loadBB = llvm::BasicBlock::Create(ctx.context, "vtable.load", entry->getParent());
    auto* doneBB = llvm::BasicBlock::Create(ctx.context, "vtable.done", entry->getParent());
    b.CreateCondBr(b.CreateIsNull(obj), doneBB, loadBB);
    b.SetInsertPoint(loadBB);
    llvm::Value* loaded = load();
    b.CreateBr(doneBB);
    b.SetInsertPoint(doneBB);
    auto* result = b.CreatePHI(ptrTy(ctx), 2, "vtable");
    result->addIncoming(fallback, entry);
    result->addIncoming(loaded, loadBB);
    return result;
}

// 类实例中（含内嵌实例）所有 GC 指针字段的地址
static void collectPointerFields(CodeGenContext& ctx, const std::string& className, llvm::Value* addr,
                                 std::vector<llvm::Value*>& out)
{
    const auto& layout = classFieldLayouts[className];
    for (size_t i = 0; i < layout.size(); ++i) {
        const TypeInfo& type = layout[i].second;
        if (!isGCPointerType(type) && !isClassValueType(type)) continue;
        llvm::Value* field = ctx.builder.CreateStructGEP(classStructTypes[className], addr, static_cast<unsigned>(i));
        if (isGCPointerType(type)) out.push_back(field);
        else collectPointerFields(ctx, type.className, field, out);
    }
}

static size_t countPointerFields(const std::string& className)
{
    size_t count = 0;
    for (const auto& [name, type] : classFieldLayouts[className]) {
        if (isGCPointerType(type)) count++;
        else if (isClassValueType(type)) count += countPointerFields(type.className);
    }
    return count;
}

// ===== RAII 清理实现 =====

// 释放 addr 处的拥有型值（不修改该地址）
static void emitDrop(llvm::Value* addr, CleanupKind kind, const std::string& className, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    if (kind == CleanupKind::String) {
        llvm::Value* str = b.CreateLoad(getVlangStringType(ctx.context), addr, "drop.str");
        b.CreateCall(runtimeFn(ctx, "free", voidTy(ctx), { ptrTy(ctx) }), { b.CreateExtractValue(str, 1) });
    } else if (kind == CleanupKind::Container) {
        llvm::Value* ptr = b.CreateLoad(ptrTy(ctx), addr, "drop.container");
        b.CreateCall(runtimeFn(ctx, "vlang_container_release", voidTy(ctx), { ptrTy(ctx) }), { ptr });
    } else if (kind == CleanupKind::ClassValue) {
        callFieldFn(ctx, className, FieldOp::DropLocal, addr);
    }
}

void emitCleanupForEntry(CodeGenContext& ctx, const CleanupEntry& entry)
{
    if (entry.kind == CleanupKind::Defer) {
        entry.deferred->run(ctx);
        return;
    }
    if (entry.kind == CleanupKind::GCRoot) {
        emitInlineRootPop(ctx);
        return;
    }
    if (entry.kind == CleanupKind::ClassValue) {
        for (size_t i = countPointerFields(entry.className); i > 0; --i) emitInlineRootPop(ctx);
    }
    emitDrop(entry.addr, entry.kind, entry.className, ctx);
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
    if (!val || !ownsResource(type)) return val;
    auto entry = entryBuilder(ctx);
    llvm::AllocaInst* slot = entry.CreateAlloca(val->getType(), nullptr, "tmp.owned");
    // 临时值可能产生于条件分支（&& / ||），入口处清零使无条件释放是安全的
    entry.CreateStore(llvm::Constant::getNullValue(val->getType()), slot);
    ctx.builder.CreateStore(val, slot);
    ctx.ownedTemps.push_back({ val, { slot, ownedKind(type), type.className } });
    return val;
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
    if (isStringType(type)) return emitStringDeepCopy(val, ctx);
    if (isContainerType(type)) {
        ctx.builder.CreateCall(runtimeFn(ctx, "vlang_container_retain", voidTy(ctx), { ptrTy(ctx) }), { val });
        return val;
    }
    llvm::AllocaInst* tmp = createEntryAlloca(ctx, val->getType(), "tmp.copy");
    ctx.builder.CreateStore(val, tmp);
    callFieldFn(ctx, type.className, FieldOp::Copy, tmp);
    return ctx.builder.CreateLoad(val->getType(), tmp);
}

// 函数入口处记录 GC 临时根水位
static llvm::Value* gcTempMark(CodeGenContext& ctx)
{
    if (!ctx.gcTempMark) {
        ctx.gcTempMark = entryBuilder(ctx).CreateCall(
            runtimeFn(ctx, "vlang_gc_temps_save", i32Ty(ctx), {}), {}, "gc.mark");
    }
    return ctx.gcTempMark;
}

void markGCTemps(CodeGenContext& ctx)
{
    gcTempMark(ctx);
    ctx.gcTempsUsed = true;
}

static void flushOwnedTemps(CodeGenContext& ctx)
{
    for (auto& [val, temp] : ctx.ownedTemps) {
        emitDrop(temp.slot, temp.kind, temp.className, ctx);
        ctx.builder.CreateStore(llvm::Constant::getNullValue(temp.slot->getAllocatedType()), temp.slot);
    }
    ctx.ownedTemps.clear();
}

void flushTemps(CodeGenContext& ctx)
{
    flushOwnedTemps(ctx);
    if (ctx.gcTempsUsed) {
        ctx.builder.CreateCall(runtimeFn(ctx, "vlang_gc_temps_restore", voidTy(ctx), { i32Ty(ctx) }), { gcTempMark(ctx) });
        ctx.gcTempsUsed = false;
    }
}

bool mayRunCode(const Expr* expr)
{
    if (!expr || dynamic_cast<const NumberExpr*>(expr) || dynamic_cast<const FloatNumberExpr*>(expr)
        || dynamic_cast<const NilExpr*>(expr) || dynamic_cast<const StringLiteralExpr*>(expr)) return false;
    if (auto* e = dynamic_cast<const IdentExpr*>(expr)) {
        SymbolInfo* symbol = identSymbol(e);
        return symbol && symbol->kind == SymbolKind::Function; // 函数作为值使用时会分配对象
    }
    if (auto* e = dynamic_cast<const MemberAccessExpr*>(expr)) {
        return e->symbol ? e->symbol->kind == SymbolKind::Function : mayRunCode(e->target.get());
    }
    if (auto* e = dynamic_cast<const BoolExpr*>(expr)) {
        return mayRunCode(e->lhs.get()) || mayRunCode(e->rhs.get())
            || mayRunCode(e->bool_lhs.get()) || mayRunCode(e->bool_rhs.get());
    }
    if (auto* e = dynamic_cast<const BinaryExpr*>(expr)) return mayRunCode(e->lhs.get()) || mayRunCode(e->rhs.get());
    if (auto* e = dynamic_cast<const UnaryExpr*>(expr)) return mayRunCode(e->rhs.get());
    if (auto* e = dynamic_cast<const DereferenceExpr*>(expr)) return mayRunCode(e->pointerExpr.get());
    if (auto* e = dynamic_cast<const AddressOfExpr*>(expr)) return mayRunCode(e->target.get());
    if (auto* e = dynamic_cast<const FormatExpr*>(expr)) {
        return std::any_of(e->parts.begin(), e->parts.end(), [](const auto& p) { return mayRunCode(p.value.get()); });
    }
    if (auto* e = dynamic_cast<const ArraySubscriptExpr*>(expr)) {
        return mayRunCode(e->array.get()) || std::any_of(e->subscript.begin(), e->subscript.end(), [](const auto& i) { return mayRunCode(i.get()); });
    }
    return true;
}

// 借用的值是否不会被其他代码释放：字面量，或未逃逸的局部变量
static bool isStableOwner(const Expr* expr)
{
    if (dynamic_cast<const StringLiteralExpr*>(expr)) return true;
    if (auto* ident = dynamic_cast<const IdentExpr*>(expr)) {
        SymbolInfo* symbol = identSymbol(ident);
        return symbol && !symbol->escapes;
    }
    return false;
}

llvm::Value* stabilize(llvm::Value* val, const Expr* expr, bool laterMayRun, CodeGenContext& ctx)
{
    if (!val || !laterMayRun) return val;
    TypeInfo type = evaluateExprType(expr);
    if (isGCPointerType(type) && val->getType()->isPointerTy()) {
        if (llvm::isa<llvm::Constant>(val)) return val;
        markGCTemps(ctx);
        ctx.builder.CreateCall(runtimeFn(ctx, "vlang_gc_temp_push", voidTy(ctx), { ptrTy(ctx) }), { val });
    } else if (ownsResource(type) && !isStableOwner(expr)) {
        bool isTemp = std::any_of(ctx.ownedTemps.begin(), ctx.ownedTemps.end(),
                                  [&](const auto& t) { return t.first == val; });
        if (!isTemp) return trackOwned(takeOwned(val, type, ctx), type, ctx);
    }
    return val;
}

void emitForEachPointer(llvm::Value* addr, const TypeInfo& type, const char* fnName, CodeGenContext& ctx)
{
    std::vector<llvm::Value*> slots;
    if (isGCPointerType(type)) slots.push_back(addr);
    else if (isClassValueType(type)) collectPointerFields(ctx, type.className, addr, slots);
    for (auto* slot : slots) {
        ctx.builder.CreateCall(runtimeFn(ctx, fnName, voidTy(ctx), { ptrTy(ctx) }),
                               { ctx.builder.CreateLoad(ptrTy(ctx), slot) });
    }
}

void emitDefaultInit(llvm::Value* addr, const TypeInfo& type, CodeGenContext& ctx, bool createContainers)
{
    llvm::Type* valueType = typeInfoToLLVMValueType(type, ctx.context);
    if (!valueType) return;
    if (isContainerType(type) && createContainers) {
        ctx.builder.CreateStore(createContainer(type, ctx), addr);
    } else if (valueType->isAggregateType() && !isStringType(type)) {
        ctx.builder.CreateMemSet(addr, ctx.builder.getInt8(0),
                                 ctx.module.getDataLayout().getTypeAllocSize(valueType), llvm::MaybeAlign());
        if (isClassValueType(type) && createContainers) callFieldFn(ctx, type.className, FieldOp::InitLocal, addr);
    } else {
        ctx.builder.CreateStore(llvm::Constant::getNullValue(valueType), addr);
    }
}

void bindVariable(llvm::Value* addr, const TypeInfo& type, CodeGenContext& ctx)
{
    if (isGCPointerType(type)) {
        emitInlineRootPush(addr, ctx);
        ctx.registerCleanup(addr, CleanupKind::GCRoot);
    } else if (isClassValueType(type)) {
        std::vector<llvm::Value*> fields;
        collectPointerFields(ctx, type.className, addr, fields);
        for (auto* field : fields) emitInlineRootPush(field, ctx);
        if (!fields.empty() || ownsResource(type)) {
            ctx.registerCleanup(addr, CleanupKind::ClassValue, type.className);
        }
    } else if (ownsResource(type)) {
        ctx.registerCleanup(addr, ownedKind(type));
    }
}

void bindParameter(llvm::Argument& arg, SymbolInfo* symbol, const TypeInfo& type, CodeGenContext& ctx)
{
    if (!symbol) return;
    arg.setName(symbol->name);
    llvm::AllocaInst* alloca = createEntryAlloca(ctx, arg.getType(), symbol->name + ".addr");
    symbol->addr = alloca;
    symbol->value = &arg;
    if (type.kind == SymbolKind::Array) {
        symbol->isFuncParam = true;
        ctx.builder.CreateStore(&arg, alloca);
        return;
    }
    // 调用方保证字符串实参在调用期间有效，只有形参会被改写时才需要副本
    bool borrowed = isStringType(type) && !symbol->isAssigned && !symbol->escapes;
    ctx.builder.CreateStore(borrowed ? &arg : takeOwned(&arg, type, ctx), alloca);
    if (!borrowed) bindVariable(alloca, type, ctx);
}

void emitReplace(llvm::Value* addr, llvm::Value* ownedVal, const TypeInfo& type, llvm::Value* owner, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    if (isStringType(type)) {
        llvm::Value* old = b.CreateLoad(ownedVal->getType(), addr, "old.str");
        b.CreateStore(ownedVal, addr);
        b.CreateCall(runtimeFn(ctx, "free", voidTy(ctx), { ptrTy(ctx) }), { b.CreateExtractValue(old, 1) });
    } else if (isContainerType(type)) {
        b.CreateCall(runtimeFn(ctx, "vlang_container_store", voidTy(ctx), { ptrTy(ctx), ptrTy(ctx), ptrTy(ctx) }),
                     { addr, ownedVal, owner ? owner : llvm::ConstantPointerNull::get(ptrTy(ctx)) });
    } else if (isClassValueType(type) && owner && anyField(type.className, isContainerType)) {
        // 内嵌实例：容器字段的引用归属取决于外层对象是否在堆上
        llvm::Function* fn = b.GetInsertBlock()->getParent();
        auto* heapBB = llvm::BasicBlock::Create(ctx.context, "replace.heap", fn);
        auto* localBB = llvm::BasicBlock::Create(ctx.context, "replace.local", fn);
        auto* doneBB = llvm::BasicBlock::Create(ctx.context, "replace.done", fn);
        llvm::Value* inHeap = b.CreateCall(runtimeFn(ctx, "vlang_gc_is_object", i32Ty(ctx), { ptrTy(ctx) }), { owner });
        b.CreateCondBr(b.CreateIsNotNull(inHeap), heapBB, localBB);
        b.SetInsertPoint(heapBB);
        callFieldFn(ctx, type.className, FieldOp::DropHeap, addr);
        b.CreateStore(ownedVal, addr);
        callFieldFn(ctx, type.className, FieldOp::Adopt, addr);
        b.CreateBr(doneBB);
        b.SetInsertPoint(localBB);
        callFieldFn(ctx, type.className, FieldOp::DropLocal, addr);
        b.CreateStore(ownedVal, addr);
        b.CreateBr(doneBB);
        b.SetInsertPoint(doneBB);
    } else if (isClassValueType(type)) {
        callFieldFn(ctx, type.className, FieldOp::DropLocal, addr);
        b.CreateStore(ownedVal, addr);
        if (owner) callFieldFn(ctx, type.className, FieldOp::Adopt, addr);
    } else {
        b.CreateStore(ownedVal, addr);
        // 写屏障须在写入之后；局部变量本身是根，owner 为空时不需要
        if (owner && isGCPointerType(type)) {
            b.CreateCall(runtimeFn(ctx, "vlang_gc_write_barrier", voidTy(ctx), { ptrTy(ctx) }), { ownedVal });
        }
    }
}

std::string describeType(const TypeInfo& type)
{
    std::string name = std::string(type.pointerLevel, '*');
    if (type.isVoid) return name + "void";
    if (type.kind == SymbolKind::Array) {
        for (size_t i = 0; i < type.dims.size(); ++i) name += (i ? ", " : "[") + std::to_string(type.dims[i]);
        TypeInfo elem{ type.isFloat ? SymbolKind::Float : SymbolKind::Int, {}, 0, type.isFloat };
        elem.intBits = type.intBits;
        elem.isUnsigned = type.isUnsigned;
        elem.floatBits = type.floatBits;
        return name + "]" + describeType(elem);
    }
    if (type.kind == SymbolKind::Class) {
        // error 与函数值本身就是引用，不带 *
        const bool isReference = type.pointerLevel > 0 && (type.className == "error" || type.className.starts_with("func("));
        return (isReference ? name.substr(1) : name) + type.className;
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
    if (isFloatType(a) && a.floatBits != b.floatBits) return false;
    if (!isFloatType(a) && (a.kind != b.kind || a.intBits != b.intBits || a.isUnsigned != b.isUnsigned)) return false;
    return std::equal(a.typeParams.begin(), a.typeParams.end(), b.typeParams.begin(), b.typeParams.end(), sameType);
}

static llvm::Value* convertChecked(const ASTNode& node, const TypeInfo& source, bool isNil, bool known,
                                   llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx)
{
    llvm::Type* target = typeInfoToLLVMValueType(type, ctx.context);
    if (!val || !target) return val;
    bool compatible = true;
    if (source.kind != SymbolKind::Invalid) {
        if (isContainerType(type) || isContainerType(source)) {
            compatible = sameType(type, source);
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
        if (isClassValueType(type) && isClassValueType(source) && isSubclassOf(source.className, type.className)) {
            message += "（子类实例不能按值当作父类使用，请改用指针 *" + type.className + "）";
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
    if (auto* ident = dynamic_cast<const IdentExpr*>(expr)) {
        SymbolInfo* symbol = identSymbol(ident);
        return !symbol || symbol->kind != SymbolKind::Function;
    }
    if (auto* member = dynamic_cast<const MemberAccessExpr*>(expr)) return !member->symbol;
    if (auto* subscript = dynamic_cast<const ArraySubscriptExpr*>(expr)) {
        return !isStringType(evaluateExprType(subscript->array.get())); // 字符串不可修改
    }
    return dynamic_cast<const DereferenceExpr*>(expr);
}

llvm::Value* emitAddress(const Expr* expr, CodeGenContext& ctx, llvm::Value** owner)
{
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
    if (auto* deref = dynamic_cast<const DereferenceExpr*>(expr)) {
        llvm::Value* ptr = deref->getPointerValue(ctx);
        if (owner) *owner = ptr;
        return ptr;
    }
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
    bool isMap = container.kind == SymbolKind::Map;
    ctx.builder.CreateCall(ctx.module.getFunction(containerPrefix(container) + "set"),
                           { containerPtr, isMap ? spill(index, ctx) : index, spill(ownedVal, ctx) });
}

// ===== 运算与调用 =====

llvm::Value* emitArithmetic(const ASTNode& node, char op, llvm::Value* lhs, llvm::Value* rhs, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    llvm::Type* strTy = getVlangStringType(ctx.context);
    if (lhs->getType() == strTy || rhs->getType() == strTy) {
        if (op != '+') {
            node.reportError("字符串仅支持 + 运算（拼接）");
            return nullptr;
        }
        if (lhs->getType() != rhs->getType()) {
            node.reportError("字符串拼接要求两侧均为字符串类型");
            return nullptr;
        }
        return emitStringConcat(lhs, rhs, ctx);
    }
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
    case '/': return b.CreateSDiv(lhs, rhs, "div");
    case '%': return b.CreateSRem(lhs, rhs, "rem");
    }
    node.reportError("不支持的二元运算符: " + opName);
    return nullptr;
}

llvm::Value* emitArithmetic(const ASTNode& node, char op, llvm::Value* lhs, llvm::Value* rhs,
                            const TypeInfo& lhsType, const TypeInfo& rhsType, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    if (!lhs || !rhs) return nullptr;
    if (lhs->getType() == getVlangStringType(ctx.context) || rhs->getType() == getVlangStringType(ctx.context)) {
        return emitArithmetic(node, op, lhs, rhs, ctx);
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
    case '/': return isUnsignedOp ? b.CreateUDiv(lhs, rhs, "udiv") : b.CreateSDiv(lhs, rhs, "sdiv");
    case '%': return isUnsignedOp ? b.CreateURem(lhs, rhs, "urem") : b.CreateSRem(lhs, rhs, "srem");
    }
    node.reportError("不支持的二元运算符: " + opName);
    return nullptr;
}

llvm::Type* promotedIntType(llvm::Value* lhs, llvm::Value* rhs, CodeGenContext& ctx)
{
    return lhs->getType()->isIntegerTy(64) || rhs->getType()->isIntegerTy(64) ? i64Ty(ctx) : i32Ty(ctx);
}

bool emitArguments(const ASTNode& node, const ArgList* args, const std::vector<TypeInfo>& paramTypes,
                   std::vector<llvm::Value*>& out, CodeGenContext& ctx, bool runsUserCode)
{
    size_t count = args ? args->args.size() : 0;
    if (count != paramTypes.size()) {
        node.reportError("参数数量不匹配：需要 " + std::to_string(paramTypes.size())
                         + " 个，传入 " + std::to_string(count) + " 个");
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        const Expr* expr = args->args[i].get();
        llvm::Value* val = expr->codeGen(ctx);
        if (!val) return false;
        const TypeInfo& type = paramTypes[i];
        if (type.kind != SymbolKind::Array) {
            val = convertValue(node, expr, val, type, ctx);
            if (!val) return false;
        } else if (!val->getType()->isPointerTy()) {
            node.reportError("类型不匹配：第 " + std::to_string(i + 1) + " 个参数需要数组");
            return false;
        }
        bool laterMayRun = runsUserCode && isStringType(type); // 其余类型由被调函数在入口处自行持有
        for (size_t j = i + 1; j < count && !laterMayRun; ++j) laterMayRun = mayRunCode(args->args[j].get());
        out.push_back(stabilize(val, expr, laterMayRun, ctx));
    }
    return true;
}

llvm::Value* finishCall(llvm::Value* call, const TypeInfo& returnType, CodeGenContext& ctx)
{
    if (call->getType()->isVoidTy()) return ctx.builder.getInt32(0);
    // 被调函数已把返回的对象指针登记为临时根
    if (returnType.pointerLevel > 0 || isClassValueType(returnType)) markGCTemps(ctx);
    return trackOwned(call, returnType, ctx);
}

llvm::Value* emitCall(const ASTNode& node, SymbolInfo* function, const ArgList* args, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    std::vector<llvm::Value*> values;
    bool isForeign = function->isBuiltin || function->isExtern;
    if (!emitArguments(node, args, function->paramTypes, values, ctx, !isForeign)) return nullptr;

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
                if (needsOwner(typeInfoFromSymbol(captured))) {
                    values.push_back(captured->owner ? captured->owner : llvm::ConstantPointerNull::get(ptrTy(ctx)));
                }
            }
        }
        return finishCall(b.CreateCall(callee, values), function->returnType, ctx);
    }

    // C 函数：字符串以 char* 传递，写出数据的内置函数在末尾附带长度
    static const std::set<std::string> takesLength{
        "vlang_os_file_write", "vlang_net_tcp_send", "vlang_net_udp_sendto" };
    if (function->isBuiltin) ensureGCRuntimeDeclared(ctx);
    llvm::Function* callee = ctx.module.getFunction(function->llvmName);
    if (!callee && function->isBuiltin) {
        // 运行时函数：字符串以 char* 传入（写出数据的附带长度），返回字符串时末参为长度
        auto cType = [&](const TypeInfo& type) -> llvm::Type* {
            if (type.isVoid && type.pointerLevel == 0) return voidTy(ctx);
            if (isStringType(type)) return ptrTy(ctx);
            llvm::Type* ty = typeInfoToLLVMValueType(type, ctx.context);
            return ty->isIntegerTy() && ty->getIntegerBitWidth() < 32 ? i32Ty(ctx) : ty;
        };
        std::vector<llvm::Type*> types;
        for (const auto& type : function->paramTypes) types.push_back(cType(type));
        if (takesLength.count(function->llvmName)) types.push_back(i32Ty(ctx));
        if (isStringType(function->returnType)) types.push_back(ptrTy(ctx));
        callee = llvm::cast<llvm::Function>(runtimeFn(ctx, function->llvmName, cType(function->returnType), types).getCallee());
    }
    if (!callee) {
        node.reportError("函数: " + function->name + " LLVM 声明未找到");
        return nullptr;
    }
    std::vector<llvm::Value*> cArgs;
    for (size_t i = 0; i < values.size(); ++i) {
        if (!isStringType(function->paramTypes[i])) {
            cArgs.push_back(values[i]);
            continue;
        }
        cArgs.push_back(stringData(values[i], ctx));
        if (function->isBuiltin && i + 1 == values.size() && takesLength.count(function->llvmName)) {
            cArgs.push_back(stringLen(values[i], ctx));
        }
    }
    bool returnsString = isStringType(function->returnType);
    llvm::FunctionType* fnTy = callee->getFunctionType();
    if (cArgs.size() + (function->isBuiltin && returnsString) != fnTy->getNumParams()) {
        node.reportError("外部函数 " + function->name + " 的参数与已有声明不一致");
        return nullptr;
    }
    for (size_t i = 0; i < cArgs.size(); ++i) {
        cArgs[i] = castValueToType(cArgs[i], fnTy->getParamType(static_cast<unsigned>(i)), ctx);
    }
    if (function->isBuiltin && returnsString) return callStringFn(function->llvmName, cArgs, ctx);

    llvm::Value* result = b.CreateCall(callee, cArgs);
    if (returnsString) {
        // C 函数返回的 char* 视为借用，存入变量时复制
        llvm::Value* str = buildString(b.getInt32(0), result, ctx);
        llvm::Value* len = b.CreateCall(runtimeFn(ctx, "strlen", i64Ty(ctx), { ptrTy(ctx) }), { stringData(str, ctx) });
        return b.CreateInsertValue(str, b.CreateTrunc(len, i32Ty(ctx)), 0);
    }
    if (result->getType()->isVoidTy() || function->returnType.kind == SymbolKind::Invalid) return b.getInt32(0);
    if (isContainerType(function->returnType)) return trackOwned(result, function->returnType, ctx); // 新建的列表
    return castValueToType(result, typeInfoToLLVMValueType(function->returnType, ctx.context), ctx);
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

void emitLeaveFunction(CodeGenContext& ctx, bool hasValue)
{
    auto& b = ctx.builder;
    std::vector<llvm::Value*> results;
    if (hasValue && ctx.retAlloca) {
        std::vector<llvm::Value*> slots;
        if (isGCPointerType(ctx.returnType)) slots.push_back(ctx.retAlloca);
        else if (isClassValueType(ctx.returnType)) collectPointerFields(ctx, ctx.returnType.className, ctx.retAlloca, slots);
        for (auto* slot : slots) results.push_back(b.CreateLoad(ptrTy(ctx), slot, "ret.ptr"));
    }
    auto forEachResult = [&](const char* fn) {
        for (auto* ptr : results) b.CreateCall(runtimeFn(ctx, fn, voidTy(ctx), { ptrTy(ctx) }), { ptr });
    };
    // 恢复水位的同时把返回的对象登记到调用方的临时根，之后才能注销本函数的根
    auto handOver = [&] {
        if (results.empty()) return;
        auto* arrayTy = llvm::ArrayType::get(ptrTy(ctx), results.size());
        llvm::Value* array = createEntryAlloca(ctx, arrayTy, "ret.ptrs");
        for (size_t i = 0; i < results.size(); ++i) {
            b.CreateStore(results[i], b.CreateConstInBoundsGEP2_32(arrayTy, array, 0, static_cast<unsigned>(i)));
        }
        b.CreateCall(runtimeFn(ctx, "vlang_gc_temps_return_many", voidTy(ctx), { i32Ty(ctx), ptrTy(ctx), i32Ty(ctx) }),
                     { gcTempMark(ctx), array, b.getInt32(static_cast<uint32_t>(results.size())) });
        ctx.gcTempsUsed = false;
    };

    flushOwnedTemps(ctx);
    if (hasPendingDefer(ctx)) {
        // defer 会执行任意代码并使用临时根，期间由 pin 保证返回的对象存活
        forEachResult("vlang_gc_pin");
        flushTemps(ctx);
        emitCleanupDownTo(ctx, 0);
        handOver();
        forEachResult("vlang_gc_unpin");
    } else {
        handOver();
        flushTemps(ctx);
        emitCleanupDownTo(ctx, 0);
    }
    b.CreateBr(ctx.returnBlock);
}

void emitReturn(const ASTNode& node, const Expr* value, CodeGenContext& ctx)
{
    if (!ctx.returnBlock) {
        node.reportError("return 语句只能在函数内使用");
        return;
    }
    if (value) {
        llvm::Value* val = value->codeGen(ctx);
        if (!val) return;
        if (ctx.retAlloca) {
            const TypeInfo& type = ctx.returnType;
            val = convertValue(node, value, val, type, ctx);
            if (!val) return;
            // 返回本函数拥有的变量：直接移出，避免复制
            if (!moveLocal(value, val, type, ctx)) val = takeOwned(val, type, ctx);
            ctx.builder.CreateStore(val, ctx.retAlloca);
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

static llvm::Value* allocateObject(uint64_t size, llvm::Constant* scan, llvm::Constant* finalizer, CodeGenContext& ctx)
{
    markGCTemps(ctx);
    return ctx.builder.CreateCall(
        runtimeFn(ctx, "vlang_gc_alloc_temp", ptrTy(ctx), { i64Ty(ctx), ptrTy(ctx), ptrTy(ctx) }),
        { ctx.builder.getInt64(size), scan, finalizer }, "closure");
}

llvm::Value* emitFunctionValue(const ASTNode& node, SymbolInfo* function, CodeGenContext& ctx)
{
    auto* callee = llvm::cast_or_null<llvm::Function>(function->value);
    if (!callee) {
        node.reportError("函数: " + function->name + " 不能作为值使用");
        return nullptr;
    }
    // 转发函数：丢弃首个参数后调用原函数
    const std::string name = "__vlang_fnval." + callee->getName().str();
    llvm::Function* thunk = ctx.module.getFunction(name);
    if (!thunk) {
        thunk = llvm::Function::Create(closureFunctionType(typeInfoFromSymbol(function), ctx),
                                       llvm::Function::InternalLinkage, name, ctx.module);
        FunctionScope scope(ctx);
        ctx.builder.SetInsertPoint(llvm::BasicBlock::Create(ctx.context, "entry", thunk));
        std::vector<llvm::Value*> args;
        for (auto& arg : thunk->args()) {
            if (arg.getArgNo() > 0) args.push_back(&arg);
        }
        llvm::Value* result = ctx.builder.CreateCall(callee, args);
        if (result->getType()->isVoidTy()) ctx.builder.CreateRetVoid();
        else ctx.builder.CreateRet(result);
    }
    auto* null = llvm::ConstantPointerNull::get(ptrTy(ctx));
    llvm::Value* obj = allocateObject(ctx.module.getDataLayout().getPointerSize(), null, null, ctx);
    ctx.builder.CreateStore(thunk, obj);
    return obj;
}

llvm::Value* emitValueCall(const ASTNode& node, const Expr* callee, const ArgList* args, CodeGenContext& ctx)
{
    const TypeInfo type = evaluateExprType(callee);
    if (!isFuncValueType(type)) {
        node.reportError("不是函数，无法调用：" + describeType(type));
        return nullptr;
    }
    llvm::Value* closure = callee->codeGen(ctx);
    if (!closure) return nullptr;
    const bool argsRun = args && std::any_of(args->args.begin(), args->args.end(),
                                             [](const auto& a) { return mayRunCode(a.get()); });
    closure = stabilize(closure, callee, argsRun, ctx);
    std::vector<llvm::Value*> values{ closure };
    if (!emitArguments(node, args, { type.typeParams.begin() + 1, type.typeParams.end() }, values, ctx)) return nullptr;
    llvm::FunctionType* fnType = closureFunctionType(type, ctx);
    llvm::Value* code = ctx.builder.CreateLoad(ptrTy(ctx), closure, "closure.code");
    return finishCall(ctx.builder.CreateCall(fnType, code, values), type.typeParams[0], ctx);
}

bool needsOwner(const TypeInfo& type)
{
    return type.pointerLevel > 0 || isContainerType(type) || isClassValueType(type);
}

llvm::Value* emitClosure(const LambdaExpr& lambda, CodeGenContext& ctx)
{
    static int counter = 0;
    auto& b = ctx.builder;
    const std::string className = "__closure." + std::to_string(counter++);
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
    llvm::Value* obj = allocateObject(ctx.module.getDataLayout().getTypeAllocSize(structTy),
                                      getClassScanFn(className, ctx), getClassFinalizer(className, ctx), ctx);
    b.CreateStore(fn, obj);
    for (size_t i = 0; i < lambda.captures.size(); ++i) {
        auto* symbol = lambda.captures[i];
        llvm::Value* source = symbol->addr;
        if (symbol->isFuncParam) source = b.CreateLoad(ptrTy(ctx), source); // 数组形参保存的是指向数组的指针
        llvm::Value* val = takeOwned(b.CreateLoad(fieldTypes[i + 1], source), layout[i + 1].second, ctx);
        b.CreateStore(val, b.CreateStructGEP(structTy, obj, static_cast<unsigned>(i + 1)));
    }
    callFieldFn(ctx, className, FieldOp::Adopt, obj);

    std::vector<std::pair<llvm::Value*, llvm::Value*>> outer;
    for (auto* symbol : lambda.captures) outer.emplace_back(symbol->addr, symbol->owner);
    emitFunctionBody(ctx, fn, lambda.returnType, [&] {
        // 执行期间保持捕获对象存活
        llvm::Argument* self = fn->getArg(0);
        self->setName("closure");
        llvm::AllocaInst* root = createEntryAlloca(ctx, ptrTy(ctx), "closure.addr");
        b.CreateStore(self, root);
        bindVariable(root, type, ctx);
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
    });
    for (size_t i = 0; i < lambda.captures.size(); ++i) {
        std::tie(lambda.captures[i]->addr, lambda.captures[i]->owner) = outer[i];
    }
    return obj;
}

// ===== 字符串 =====

llvm::Value* stringLen(llvm::Value* str, CodeGenContext& ctx)
{
    return ctx.builder.CreateExtractValue(str, 0, "str.len");
}

llvm::Value* stringData(llvm::Value* str, CodeGenContext& ctx)
{
    llvm::Value* data = ctx.builder.CreateExtractValue(str, 1, "str.data");
    if (llvm::isa<llvm::GlobalVariable>(data)) return data; // 字面量
    llvm::Value* empty = ctx.module.getNamedGlobal("__vlang_empty_str");
    if (!empty) empty = ctx.builder.CreateGlobalString("", "__vlang_empty_str");
    return ctx.builder.CreateSelect(ctx.builder.CreateIsNull(data), empty, data, "str.cstr");
}

llvm::Value* buildString(llvm::Value* len, llvm::Value* data, CodeGenContext& ctx)
{
    llvm::Value* result = llvm::UndefValue::get(getVlangStringType(ctx.context));
    result = ctx.builder.CreateInsertValue(result, len, 0);
    return ctx.builder.CreateInsertValue(result, data, 1);
}

llvm::Value* callStringFn(const std::string& name, std::vector<llvm::Value*> args, CodeGenContext& ctx)
{
    llvm::AllocaInst* outLen = createEntryAlloca(ctx, i32Ty(ctx), "out.len");
    args.push_back(outLen);
    std::vector<llvm::Type*> argTypes;
    for (auto* arg : args) argTypes.push_back(arg->getType());
    llvm::Value* data = ctx.builder.CreateCall(runtimeFn(ctx, name, ptrTy(ctx), argTypes), args, "str.new");
    llvm::Value* len = ctx.builder.CreateLoad(i32Ty(ctx), outLen);
    return trackOwned(buildString(len, data, ctx), TypeInfo{ SymbolKind::String, {}, 0 }, ctx);
}

llvm::Value* emitStringConcat(llvm::Value* lhs, llvm::Value* rhs, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    return callStringFn("vlang_string_concat", {
        b.CreateExtractValue(lhs, 1), b.CreateExtractValue(lhs, 0),
        b.CreateExtractValue(rhs, 1), b.CreateExtractValue(rhs, 0) }, ctx);
}

llvm::Value* emitStringDeepCopy(llvm::Value* str, CodeGenContext& ctx)
{
    llvm::Value* len = ctx.builder.CreateExtractValue(str, 0);
    llvm::Value* data = ctx.builder.CreateExtractValue(str, 1);
    llvm::Value* copy = ctx.builder.CreateCall(
        runtimeFn(ctx, "vlang_string_dup", ptrTy(ctx), { ptrTy(ctx), i32Ty(ctx) }), { data, len }, "str.dup");
    return buildString(len, copy, ctx);
}

// ===== 容器创建 =====

llvm::Value* createContainer(const TypeInfo& type, CodeGenContext& ctx)
{
    ensureContainerRuntimeDeclared(ctx);
    auto i64 = [&](uint64_t v) { return llvm::ConstantInt::get(i64Ty(ctx), v); };
    TypeInfo elem = containerElemType(type);
    auto holdsReferences = [](const TypeInfo& t) {
        return isClassValueType(t) && (ownsResource(t) || countPointerFields(t.className) > 0);
    };
    if (holdsReferences(elem) || (type.kind == SymbolKind::Map && holdsReferences(containerKeyType(type)))) {
        reportErrorAt("代码生成", 0, 0, "含字符串、容器或指针字段的类不能按值存入容器，请改用指针 *" + elem.className);
    }
    std::string name;
    std::vector<llvm::Value*> args{ i64(getTypeAllocSize(elem, ctx)) };
    switch (type.kind) {
    case SymbolKind::Vector:  name = "vector"; break;
    case SymbolKind::Deque:   name = "deque"; break;
    case SymbolKind::Queue:   name = "queue"; break;
    case SymbolKind::Channel: name = "channel"; args.push_back(i64(type.channelCapacity)); break;
    case SymbolKind::Map: {
        TypeInfo key = containerKeyType(type);
        name = "map";
        args = { i64(getTypeAllocSize(key, ctx)), args[0],
                 llvm::ConstantInt::get(i32Ty(ctx), getMapKeyTypeTag(key)) };
        break;
    }
    default: return llvm::ConstantPointerNull::get(ptrTy(ctx));
    }
    llvm::Value* container = ctx.builder.CreateCall(ctx.module.getFunction("vlang_" + name + "_create"), args, name + ".new");

    int elemKind = isStringType(elem) ? 1 : elem.pointerLevel > 0 ? 2 : isContainerType(elem) ? 3 : 0; // VLANG_ELEM_*
    bool pointerKey = type.kind == SymbolKind::Map && containerKeyType(type).pointerLevel > 0;
    if (elemKind != 0 || pointerKey) {
        ctx.builder.CreateCall(runtimeFn(ctx, "vlang_" + name + "_set_kind", voidTy(ctx), { ptrTy(ctx), i32Ty(ctx) }),
                               { container, llvm::ConstantInt::get(i32Ty(ctx), elemKind) });
    }
    return container;
}
