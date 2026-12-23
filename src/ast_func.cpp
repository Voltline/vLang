#include "ast.h"
#include "codegen_utils.h"
#include "errorReporter.h"
#include <llvm/IR/Type.h>
#include <llvm/IR/DerivedTypes.h>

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

llvm::Value* Func::codeGen(CodeGenContext& ctx) const
{
    const std::string& funcName = name->ident;
    SymbolInfo* funcSymbol = scope->lookup(funcName);
    if (!funcSymbol) {
        reportError("函数符号 " + funcName + " 不存在");
        return nullptr;
    }

    std::vector<llvm::Type*> argTypes;
    for (const auto& type : funcSymbol->paramTypes) {
        argTypes.push_back(typeInfoToLLVMType(type, ctx.context, true));
        if (!argTypes.back()) {
            reportError("函数 " + funcName + " 的参数类型未知");
            return nullptr;
        }
    }
    // 隐式捕获参数（传递变量地址）
    argTypes.insert(argTypes.end(), captures.size(), llvm::PointerType::get(ctx.context, 0));

    // C 入口占用 main 这一名称；其余重名由 LLVM 自动加后缀
    std::string llvmName = funcName;
    if (funcName == "main") llvmName = scope->getParent() ? "main.nested" : "__vlang_user_main";
    llvm::Function* function = llvm::Function::Create(
        llvm::FunctionType::get(returnLLVMType(returnType, ctx), argTypes, false),
        llvm::Function::ExternalLinkage, llvmName, ctx.module);
    funcSymbol->llvmName = function->getName().str();
    funcSymbol->value = function;

    std::vector<llvm::Value*> outerAddrs;
    for (auto* captured : captures) outerAddrs.push_back(captured->addr);

    emitFunctionBody(ctx, function, returnType, [&] {
        size_t idx = 0;
        if (params) {
            for (const auto& param : params->params) {
                bindParameter(*function->getArg(idx++), body_scope->lookupLocal(param->ident), param->type, ctx);
            }
        }
        for (auto* captured : captures) {
            llvm::Argument* arg = function->getArg(idx++);
            arg->setName(captured->name + "_capture");
            captured->addr = arg;
        }
        stmts->codeGen(ctx);
        emitReturn(*this, return_value.get(), ctx);
    });

    // 恢复捕获符号在外层函数中的地址
    for (size_t i = 0; i < captures.size(); ++i) captures[i]->addr = outerAddrs[i];
    return function;
}

// ===== 函数调用语句节点 =====
FuncCallStmt::FuncCallStmt(std::unique_ptr<IdentExpr> name, std::unique_ptr<ArgList> args)
    : name(std::move(name)), args(std::move(args)) {}

void FuncCallStmt::print(int indent) const 
{
    std::cout << std::string(indent, ' ') << "Call" << std::endl;
    name->print(indent + 2);
    if (args) {
        args->print(indent + 2);
    }
}

llvm::Value* FuncCallStmt::codeGen(CodeGenContext& ctx) const
{
    SymbolInfo* function = scope->lookup(name->ident);
    if (!function || function->kind != SymbolKind::Function) {
        reportError("函数: " + name->ident + " 未定义");
        return nullptr;
    }
    return emitCall(*this, function, args.get(), ctx);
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

FuncCallExpr::FuncCallExpr(std::unique_ptr<FuncCallStmt> funcCallStmt) 
    : name(std::move(funcCallStmt->name)), args(std::move(funcCallStmt->args)) {}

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
    SymbolInfo* function = scope->lookup(name->ident);
    if (!function || function->kind != SymbolKind::Function) {
        reportError("函数: " + name->ident + " 未定义");
        return nullptr;
    }
    return emitCall(*this, function, args.get(), ctx);
}
