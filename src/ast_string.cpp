#include "ast.h"
#include "codegen_utils.h"
#include "errorReporter.h"
#include <llvm/IR/Type.h>
#include <llvm/IR/DerivedTypes.h>

// ===== 字符串字面量节点 =====
StringLiteralExpr::StringLiteralExpr(const std::string& val) : value(val) {}

void StringLiteralExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "String(\"" << value << "\")" << std::endl;
}

llvm::Value* StringLiteralExpr::codeGen(CodeGenContext& ctx) const
{
    llvm::Constant* data = ctx.builder.CreateGlobalString(value, ".str");
    return buildString(ctx.builder.getInt32(static_cast<uint32_t>(value.size())), data, ctx);
}

// ===== strlen 内建函数节点 =====
StrlenExpr::StrlenExpr(std::unique_ptr<Expr> target) : target(std::move(target)) {}

void StrlenExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Strlen" << std::endl;
    if (target) target->print(indent + 2);
}

llvm::Value* StrlenExpr::codeGen(CodeGenContext& ctx) const
{
    llvm::Value* val = target->codeGen(ctx);
    if (!val) {
        reportError("strlen 参数表达式生成失败");
        return nullptr;
    }
    llvm::StructType* strTy = getVlangStringType(ctx.context);
    if (val->getType() != strTy) {
        reportError("strlen 仅支持字符串类型参数");
        return nullptr;
    }
    // 直接提取 len 字段（index 0）
    return ctx.builder.CreateExtractValue(val, 0, "str_len");
}

// ===== readln 内建函数节点 =====

void ReadlnExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Readln" << std::endl;
}

llvm::Value* ReadlnExpr::codeGen(CodeGenContext& ctx) const
{
    return callStringFn("vlang_readln", {}, ctx);
}

// ===== itos 内建函数节点 =====

ItosExpr::ItosExpr(std::unique_ptr<Expr> value) : value(std::move(value)) {}

void ItosExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Itos" << std::endl;
    if (value) value->print(indent + 2);
}

llvm::Value* ItosExpr::codeGen(CodeGenContext& ctx) const
{
    llvm::Value* val = value->codeGen(ctx);
    if (!val) { reportError("itos 参数表达式生成失败"); return nullptr; }
    if (val->getType()->isAggregateType()) { reportError("itos 仅支持数值参数"); return nullptr; }

    bool wide = val->getType()->isIntegerTy(64);
    llvm::Type* argTy = wide ? ctx.builder.getInt64Ty() : ctx.builder.getInt32Ty();
    return callStringFn(wide ? "vlang_i64tos" : "vlang_itos", { castValueToType(val, argTy, ctx) }, ctx);
}
