/*
 * SpawnStmt — goroutine-like 并发块的代码生成
 *
 * 外层变量按值捕获，捕获列表由语义分析给出。各类值的所有权：
 *   - 字符串：spawn 块持有独立副本
 *   - 容器 / channel：与外层共享同一实例，spawn 块持有一个引用
 *   - 对象指针：从 spawn 调用点到块内登记根之前由 pin 保活
 *   - 数组：复制内容
 */
#include "ast.h"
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

llvm::Value* SpawnStmt::codeGen(CodeGenContext& ctx) const
{
    static int spawnCounter = 0;
    const std::string id = std::to_string(spawnCounter++);
    auto& b = ctx.builder;
    auto* ptrTy = llvm::PointerType::get(ctx.context, 0);
    auto* voidTy = llvm::Type::getVoidTy(ctx.context);

    std::vector<TypeInfo> types;
    std::vector<llvm::Type*> fieldTypes;
    for (auto* symbol : captures) {
        if (!symbol->addr) {
            reportError("捕获变量: " + symbol->name + " 不可用");
            return nullptr;
        }
        types.push_back(typeInfoFromSymbol(symbol));
        fieldTypes.push_back(typeInfoToLLVMValueType(types.back(), ctx.context));
    }
    auto* captureTy = llvm::StructType::create(ctx.context, fieldTypes, "__spawn_capture_" + id);

    // ------ 调用点：填充捕获结构 ------
    ensureStringRuntimeDeclared(ctx);
    uint64_t size = std::max<uint64_t>(1, ctx.module.getDataLayout().getTypeAllocSize(captureTy));
    llvm::Value* capture = b.CreateCall(ctx.module.getFunction("malloc"), { b.getInt64(size) }, "spawn.cap");
    for (size_t i = 0; i < captures.size(); ++i) {
        llvm::Value* source = captures[i]->addr;
        if (captures[i]->isFuncParam) source = b.CreateLoad(ptrTy, source); // 数组形参保存的是指向数组的指针
        llvm::Value* val = takeOwned(b.CreateLoad(fieldTypes[i], source), types[i], ctx);
        llvm::Value* field = b.CreateStructGEP(captureTy, capture, static_cast<unsigned>(i), "cap." + captures[i]->name);
        b.CreateStore(val, field);
        emitForEachPointer(field, types[i], "vlang_gc_pin", ctx);
    }

    // ------ 线程入口 ------
    auto* wrapper = llvm::Function::Create(llvm::FunctionType::get(voidTy, { ptrTy }, false),
                                           llvm::Function::InternalLinkage, "__spawn_fn_" + id, ctx.module);
    std::vector<std::pair<llvm::Value*, llvm::Value*>> outer;
    for (auto* symbol : captures) outer.emplace_back(symbol->addr, symbol->owner);

    TypeInfo voidType;
    voidType.isVoid = true;
    emitFunctionBody(ctx, wrapper, voidType, [&] {
        llvm::Value* arg = wrapper->getArg(0);
        for (size_t i = 0; i < captures.size(); ++i) {
            llvm::Value* field = b.CreateStructGEP(captureTy, arg, static_cast<unsigned>(i));
            llvm::AllocaInst* local = createEntryAlloca(ctx, fieldTypes[i], captures[i]->name + ".local");
            b.CreateStore(b.CreateLoad(fieldTypes[i], field), local);
            bindVariable(local, types[i], ctx);
            emitForEachPointer(local, types[i], "vlang_gc_unpin", ctx);
            captures[i]->addr = local;
            captures[i]->owner = nullptr;
            if (captures[i]->isFuncParam) {
                captures[i]->addr = createEntryAlloca(ctx, ptrTy, captures[i]->name + ".slot");
                b.CreateStore(local, captures[i]->addr);
            }
        }
        b.CreateCall(ctx.module.getFunction("free"), { arg });
        body->codeGen(ctx);
        emitReturn(*this, nullptr, ctx);
    });
    for (size_t i = 0; i < captures.size(); ++i) {
        captures[i]->addr = outer[i].first;
        captures[i]->owner = outer[i].second;
    }

    b.CreateCall(runtimeFn(ctx, "vlang_thread_spawn", voidTy, { ptrTy, ptrTy }), { wrapper, capture });
    return nullptr;
}
