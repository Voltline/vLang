#include "ast.h"
#include "debuginfo.h"
#include "codegen_utils.h"
#include "errorReporter.h"
#include <llvm/IR/Type.h>
#include <llvm/IR/DerivedTypes.h>
#include <functional>

// 当前正在代码生成的类名（仅本文件使用）
static std::string currentClassNameCodegen;

static std::vector<TypeInfo> paramTypesOf(const ParamList* params)
{
    std::vector<TypeInfo> types;
    if (params) {
        for (const auto& param : params->params) types.push_back(param->type);
    }
    return types;
}

// 声明构造 / 析构 / 普通方法，首参为 this
static void declareMember(const ASTNode& node, const std::string& llvmName, const ParamList* params,
                          llvm::Type* returnType, CodeGenContext& ctx)
{
    std::vector<llvm::Type*> argTypes{ llvm::PointerType::get(ctx.context, 0) };
    std::vector<TypeInfo> types = paramTypesOf(params);
    for (const auto& type : types) {
        llvm::Type* argType = typeInfoToLLVMType(type, ctx.context, true);
        if (!argType) {
            node.reportError("参数类型未知");
            return;
        }
        argTypes.push_back(argType);
    }
    llvm::Function::Create(llvm::FunctionType::get(returnType, argTypes, false),
                           llvm::Function::InternalLinkage, llvmName, ctx.module);
    memberParamTypes[llvmName] = types;
}

static llvm::Function* defineMember(const ASTNode& node, const std::string& llvmName, const ParamList* params,
                                    const TypeInfo& returnType, Scope* bodyScope, const StmtList* body,
                                    const Expr* returnValue, CodeGenContext& ctx,
                                    const std::function<void(llvm::Value*)>& prologue = {})
{
    llvm::Function* function = ctx.module.getFunction(llvmName);
    if (!function) {
        node.reportError("成员函数未声明：" + llvmName);
        return nullptr;
    }
    emitFunctionBody(ctx, function, returnType, [&] {
        TypeInfo thisType{ SymbolKind::Class, {}, 1, false, currentClassNameCodegen };
        bindParameter(*function->getArg(0), bodyScope->lookupLocal("this"), thisType, ctx);
        // struct 方法的 this 也是指向接收者的指针，bindParameter 已按引用描述
        if (params) {
            unsigned idx = 1;
            for (const auto& param : params->params) {
                bindParameter(*function->getArg(idx++), bodyScope->lookupLocal(param->ident), param->type, ctx);
            }
        }
        if (prologue) prologue(function->getArg(0));
        if (body) body->codeGen(ctx);
        emitReturn(node, returnValue, ctx);
    }, &node, llvmName);
    return function;
}

static TypeInfo voidTypeInfo()
{
    TypeInfo type;
    type.isVoid = true;
    return type;
}

// ===== 类字段 =====
FieldDecl::FieldDecl(std::unique_ptr<IdentExpr> name, TypeInfo type)
    : name(std::move(name))
    , type(std::move(type)) {}

void FieldDecl::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "FieldDecl" << std::endl;
    name->print(indent + 2);
}

llvm::Value* FieldDecl::codeGen(CodeGenContext& ctx) const
{
    reportError("暂未实现类字段的代码生成");
    return nullptr;
}

// ===== 构造函数 =====
CtorDecl::CtorDecl(std::unique_ptr<IdentExpr> name, std::unique_ptr<ParamList> params, std::unique_ptr<StmtList> body)
    : name(std::move(name))
    , params(std::move(params))
    , body(std::move(body)) {}

void CtorDecl::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "CtorDecl" << std::endl;
    name->print(indent + 2);
    if (params) params->print(indent + 2);
    if (body) body->print(indent + 2);
}

llvm::Value* CtorDecl::codeGen(CodeGenContext& ctx) const
{
    return defineMember(*this, buildCtorName(currentClassNameCodegen, params ? params->params.size() : 0),
                        params.get(), voidTypeInfo(), bodyScope, body.get(), nullptr, ctx, [&](llvm::Value* self) {
        if (!implicitSuper) return;
        const std::string owner = ctorOwner(classBases[currentClassNameCodegen], 0);
        if (!owner.empty()) ctx.builder.CreateCall(ctx.module.getFunction(buildCtorName(owner, 0)), { self });
    });
}

// ===== 析构函数 =====
DtorDecl::DtorDecl(std::unique_ptr<IdentExpr> name, std::unique_ptr<StmtList> body)
    : name(std::move(name))
    , body(std::move(body))
    , bodyScope(nullptr) {}

void DtorDecl::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "DtorDecl" << std::endl;
    name->print(indent + 2);
    if (body) body->print(indent + 2);
}

llvm::Value* DtorDecl::codeGen(CodeGenContext& ctx) const
{
    return defineMember(*this, buildDtorName(currentClassNameCodegen), nullptr, voidTypeInfo(),
                        bodyScope, body.get(), nullptr, ctx);
}

// ===== 方法 =====
MethodDecl::MethodDecl(std::unique_ptr<IdentExpr> name, std::unique_ptr<ParamList> params, std::unique_ptr<StmtList> body, std::unique_ptr<Expr> return_value, TypeInfo returnType)
    : name(std::move(name))
    , params(std::move(params))
    , body(std::move(body))
    , return_value(std::move(return_value))
    , returnType(std::move(returnType))
    , bodyScope(nullptr) {}

void MethodDecl::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "MethodDecl" << std::endl;
    name->print(indent + 2);
    if (params) params->print(indent + 2);
    if (body) body->print(indent + 2);
    if (return_value) return_value->print(indent + 2);
}

llvm::Value* MethodDecl::codeGen(CodeGenContext& ctx) const
{
    return defineMember(*this, currentClassNameCodegen + "." + name->ident, params.get(), returnType,
                        bodyScope, body.get(), return_value.get(), ctx);
}

// ===== 类声明 =====
ClassDecl::ClassDecl(std::unique_ptr<IdentExpr> name,
                     std::unique_ptr<IdentExpr> baseClass,
                     std::vector<std::unique_ptr<FieldDecl>> fields,
                     std::vector<std::unique_ptr<MethodDecl>> methods,
                     std::vector<std::unique_ptr<CtorDecl>> ctors,
                     std::unique_ptr<DtorDecl> dtor)
    : name(std::move(name))
    , baseClass(std::move(baseClass))
    , fields(std::move(fields))
    , methods(std::move(methods))
    , ctors(std::move(ctors))
    , dtor(std::move(dtor)) {}

void ClassDecl::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "ClassDecl(" << *name << ")" << std::endl;
    if (baseClass) {
        std::cout << std::string(indent + 2, ' ') << "extends ";
        baseClass->print(0);
    }
    for (const auto& field : fields) {
        field->print(indent + 2);
    }
    for (const auto& ctor : ctors) {
        ctor->print(indent + 2);
    }
    if (dtor) {
        dtor->print(indent + 2);
    }
    for (const auto& method : methods) {
        method->print(indent + 2);
    }
}

void ClassDecl::declareType(CodeGenContext& ctx) const
{
    classStructTypes[name->ident] = llvm::StructType::create(ctx.context, name->ident);
}

// 反射查找表：字符串引用的数组
static void emitNameTable(const std::string& tableName, const std::vector<std::string>& names, CodeGenContext& ctx)
{
    if (names.empty()) return;
    std::vector<llvm::Constant*> elements;
    for (const auto& text : names) elements.push_back(stringLiteral(text, ctx));
    auto* tableTy = llvm::ArrayType::get(ctx.builder.getPtrTy(), elements.size());
    new llvm::GlobalVariable(ctx.module, tableTy, true, llvm::GlobalValue::PrivateLinkage,
                             llvm::ConstantArray::get(tableTy, elements), tableName);
}

void ClassDecl::declareMembers(CodeGenContext& ctx) const
{
    const std::string& className = name->ident;
    std::vector<llvm::Type*> fieldTypes;
    std::vector<std::string> fieldNames;
    const auto& dl = ctx.module.getDataLayout();
    if (isUnion) {
        uint64_t maxSize = 1, maxAlign = 1;
        for (const auto& [fieldName, fieldType] : classFieldLayouts[className]) {
            llvm::Type* type = typeInfoToLLVMValueType(fieldType, ctx.context);
            if (!type) { reportError("无法为字段生成类型：" + fieldName); return; }
            uint64_t sz = dl.getTypeAllocSize(type);
            uint64_t al = dl.getABITypeAlign(type).value();
            if (sz > maxSize) maxSize = sz;
            if (al > maxAlign) maxAlign = al;
            fieldNames.push_back(fieldName);
        }
        if (customAlign > maxAlign) maxAlign = customAlign;
        uint64_t totalSize = ((maxSize + maxAlign - 1) / maxAlign) * maxAlign;
        uint64_t unit = maxAlign >= 8 ? 8 : maxAlign >= 4 ? 4 : maxAlign >= 2 ? 2 : 1;
        llvm::Type* unitTy = llvm::Type::getIntNTy(ctx.context, static_cast<unsigned>(unit * 8));
        fieldTypes.push_back(llvm::ArrayType::get(unitTy, totalSize / unit));
        classStructTypes[className]->setBody(fieldTypes, false);
    } else {
        for (const auto& [fieldName, fieldType] : classFieldLayouts[className]) {
            llvm::Type* type = typeInfoToLLVMValueType(fieldType, ctx.context);
            if (!type) {
                reportError("无法为字段生成类型：" + fieldName);
                return;
            }
            fieldTypes.push_back(type);
            fieldNames.push_back(fieldName);
        }
        classStructTypes[className]->setBody(fieldTypes, isPacked);
        if (customAlign > 0) {
            uint64_t curSize = dl.getTypeAllocSize(classStructTypes[className]);
            uint64_t padded = ((curSize + customAlign - 1) / customAlign) * customAlign;
            if (padded > curSize) {
                fieldTypes.push_back(llvm::ArrayType::get(llvm::Type::getInt8Ty(ctx.context), padded - curSize));
                classStructTypes[className]->setBody(fieldTypes, isPacked);
            }
        }
    }

    llvm::Type* voidTy = ctx.builder.getVoidTy();
    for (const auto& ctor : ctors) {
        declareMember(*ctor, buildCtorName(className, ctor->params ? ctor->params->params.size() : 0),
                      ctor->params.get(), voidTy, ctx);
    }
    if (dtor) declareMember(*dtor, buildDtorName(className), nullptr, voidTy, ctx);
    for (const auto& method : methods) {
        declareMember(*method, className + "." + method->name->ident, method->params.get(),
                      returnLLVMType(method->returnType, ctx), ctx);
    }
    emitNameTable("__vlang_reflect_fields_" + className, fieldNames, ctx);
    emitNameTable("__vlang_reflect_methods_" + className, classMethodNames[className], ctx);
}

llvm::Value* ClassDecl::codeGen(CodeGenContext& ctx) const
{
    currentClassNameCodegen = name->ident;
    for (const auto& ctor : ctors) ctor->codeGen(ctx);
    if (dtor) dtor->codeGen(ctx);
    for (const auto& method : methods) method->codeGen(ctx);
    currentClassNameCodegen.clear();
    return nullptr;
}
