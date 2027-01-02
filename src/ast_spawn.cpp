/*
 * SpawnStmt — goroutine-like 并发块的代码生成
 *
 * 外层变量按值捕获，捕获列表由语义分析给出。各类值的所有权：
 *   - 字符串、容器、channel、对象与函数值：与外层共享，spawn 块持有一个引用（计数为原子操作）
 *   - 数组：复制内容
 */
#include "ast.h"
#include "debuginfo.h"
#include "codegen_utils.h"
#include "errorReporter.h"
#include <llvm/IR/Type.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/DataLayout.h>

SpawnStmt::SpawnStmt(std::unique_ptr<StmtList> body)
    : body(std::move(body)) {}

void SpawnStmt::print(int indent) const {
    std::cout << std::string(indent, ' ') << "Spawn" << std::endl;
    if (body) body->print(indent + 2);
}

// 任务的捕获结构和两个入口：run 消费捕获结构（取出变量、free、执行函数体），
// drop 在任务没执行就被丢弃时释放捕获的值。spawn 和 job { ... } 共用
static llvm::Value* emitTaskClosure(const ASTNode& node, const std::vector<SymbolInfo*>& captures, const StmtList* body,
                                    const std::string& kind, CodeGenContext& ctx, llvm::Function*& runFn, llvm::Function*& dropFn)
{
    const std::string id = std::to_string(node.fileId) + "_" + std::to_string(nextFileCounter(kind, node.fileId));
    auto& b = ctx.builder;
    auto* ptrTy = llvm::PointerType::get(ctx.context, 0);
    auto* voidTy = llvm::Type::getVoidTy(ctx.context);

    std::vector<TypeInfo> types;
    std::vector<llvm::Type*> fieldTypes;
    for (auto* symbol : captures) {
        if (!symbol->addr) {
            node.reportError("捕获变量: " + symbol->name + " 不可用");
            return nullptr;
        }
        types.push_back(typeInfoFromSymbol(symbol));
        fieldTypes.push_back(typeInfoToLLVMValueType(types.back(), ctx.context));
    }
    auto* captureTy = llvm::StructType::create(ctx.context, fieldTypes, "__" + kind + "_capture_" + id);

    // ------ 调用点：填充捕获结构 ------
    ensureStringRuntimeDeclared(ctx);
    uint64_t size = std::max<uint64_t>(1, ctx.module.getDataLayout().getTypeAllocSize(captureTy));
    llvm::Value* capture = b.CreateCall(ctx.module.getFunction("malloc"), { b.getInt64(size) }, kind + ".cap");
    for (size_t i = 0; i < captures.size(); ++i) {
        llvm::Value* source = captures[i]->addr;
        if (captures[i]->isFuncParam) source = b.CreateLoad(ptrTy, source); // 数组形参保存的是指向数组的指针
        llvm::Value* val = takeOwned(b.CreateLoad(fieldTypes[i], source), types[i], ctx);
        llvm::Value* field = b.CreateStructGEP(captureTy, capture, static_cast<unsigned>(i), "cap." + captures[i]->name);
        b.CreateStore(val, field);
    }

    std::vector<std::pair<llvm::Value*, llvm::Value*>> outer;
    for (auto* symbol : captures) outer.emplace_back(symbol->addr, symbol->owner);
    TypeInfo voidType;
    voidType.isVoid = true;
    // 取出捕获的变量作为入口函数的局部变量（离开作用域时释放）；withBody 为假时只释放
    const auto entry = [&](llvm::Function* fn, bool withBody) {
        emitFunctionBody(ctx, fn, voidType, [&] {
            llvm::Value* arg = fn->getArg(0);
            for (size_t i = 0; i < captures.size(); ++i) {
                llvm::Value* field = b.CreateStructGEP(captureTy, arg, static_cast<unsigned>(i));
                llvm::AllocaInst* local = createEntryAlloca(ctx, fieldTypes[i], captures[i]->name + ".local");
                b.CreateStore(b.CreateLoad(fieldTypes[i], field), local);
                bindVariable(local, types[i], ctx);
                captures[i]->addr = local;
                captures[i]->owner = nullptr;
                if (captures[i]->isFuncParam) {
                    captures[i]->addr = createEntryAlloca(ctx, ptrTy, captures[i]->name + ".slot");
                    b.CreateStore(local, captures[i]->addr);
                }
            }
            b.CreateCall(ctx.module.getFunction("free"), { arg });
            if (withBody) body->codeGen(ctx);
            emitReturn(node, nullptr, ctx);
        }, &node, "<" + kind + ">");
        for (size_t i = 0; i < captures.size(); ++i) {
            captures[i]->addr = outer[i].first;
            captures[i]->owner = outer[i].second;
        }
    };
    runFn = llvm::Function::Create(llvm::FunctionType::get(voidTy, { ptrTy }, false),
                                   llvm::Function::InternalLinkage, "__" + kind + "_fn_" + id, ctx.module);
    entry(runFn, true);
    dropFn = nullptr;
    if (kind == "job") {
        dropFn = llvm::Function::Create(llvm::FunctionType::get(voidTy, { ptrTy }, false),
                                        llvm::Function::InternalLinkage, "__job_drop_" + id, ctx.module);
        entry(dropFn, false);
    }
    return capture;
}

llvm::Value* SpawnStmt::codeGen(CodeGenContext& ctx) const
{
    llvm::Function *run = nullptr, *drop = nullptr;
    llvm::Value* capture = emitTaskClosure(*this, captures, body.get(), "spawn", ctx, run, drop);
    if (!capture) return nullptr;
    auto* ptrTy = llvm::PointerType::get(ctx.context, 0);
    ctx.builder.CreateCall(runtimeFn(ctx, "vlang_thread_spawn", llvm::Type::getVoidTy(ctx.context), { ptrTy, ptrTy }), { run, capture });
    return nullptr;
}

JobExpr::JobExpr(std::unique_ptr<StmtList> body)
    : body(std::move(body)) {}

void JobExpr::print(int indent) const {
    std::cout << std::string(indent, ' ') << "Job" << std::endl;
    if (body) body->print(indent + 2);
}

llvm::Value* JobExpr::codeGen(CodeGenContext& ctx) const
{
    llvm::Function *run = nullptr, *drop = nullptr;
    llvm::Value* capture = emitTaskClosure(*this, captures, body.get(), "job", ctx, run, drop);
    if (!capture) return nullptr;
    auto* ptrTy = llvm::PointerType::get(ctx.context, 0);
    llvm::Value* job = ctx.builder.CreateCall(runtimeFn(ctx, "vlang_job_new", ptrTy, { ptrTy, ptrTy, ptrTy }), { run, drop, capture }, "job");
    TypeInfo type{ SymbolKind::Sync, {}, 0 };
    type.className = "job";
    return trackOwned(job, type, ctx);
}
