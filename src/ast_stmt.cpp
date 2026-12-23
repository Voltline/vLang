#include "ast.h"
#include "codegen_utils.h"
#include "errorReporter.h"
#include <llvm/IR/Type.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/DataLayout.h>
#include <algorithm>
#include <functional>

// ===== 声明语句节点 =====
DeclareStmt::DeclareStmt(std::unique_ptr<IdentExpr> name, std::unique_ptr<Expr> expr)
    : name(std::move(name)), expr(std::move(expr)) {}

void DeclareStmt::print(int indent) const  
{
    std::cout << std::string(indent, ' ') << "Declare" << std::endl;
    name->print(indent + 2);
    if (expr) {
        expr->print(indent + 2);
    }
}

llvm::Value* DeclareStmt::codeGen(CodeGenContext& ctx) const
{
    const TypeInfo& type = name->type;
    llvm::Type* valueType = typeInfoToLLVMValueType(type, ctx.context);
    SymbolInfo* symbol = scope->lookupLocal(name->ident);
    if (!valueType || !symbol) {
        reportError("无法为变量: " + name->ident + " 分配空间");
        return nullptr;
    }

    llvm::Value* init = nullptr;
    if (expr) {
        init = takeOwned(convertValue(*this, expr.get(), expr->codeGen(ctx), type, ctx), type, ctx);
        if (!init) return nullptr;
    }
    llvm::AllocaInst* alloca = createEntryAlloca(ctx, valueType, name->ident);
    if (init) ctx.builder.CreateStore(init, alloca);
    else emitDefaultInit(alloca, type, ctx);
    symbol->addr = alloca;
    bindVariable(alloca, type, ctx);
    return alloca;
}

// ===== 赋值语句节点 =====
AssignStmt::AssignStmt(std::unique_ptr<Expr> name, std::unique_ptr<Expr> expr, std::string compoundOp)
    : name(std::move(name)), expr(std::move(expr)), compoundOp(std::move(compoundOp)) {}

void AssignStmt::print(int indent) const  
{
    std::cout << std::string(indent, ' ') << "Assign" << std::endl;
    name->print(indent + 2);
    expr->print(indent + 2);
}

llvm::Value* AssignStmt::codeGen(CodeGenContext& ctx) const
{
    const TypeInfo type = evaluateExprType(name.get());
    if (type.kind == SymbolKind::Array) {
        reportError("不支持对数组整体赋值");
        return nullptr;
    }
    llvm::Value* rhs = expr->codeGen(ctx);
    if (!rhs) {
        reportError("赋值右侧表达式生成失败");
        return nullptr;
    }
    rhs = stabilize(rhs, expr.get(), mayRunCode(name.get()), ctx);

    // 由旧值与右侧得到拥有型的新值；addr 仅用于复合赋值读取旧值
    auto newValue = [&](llvm::Value* addr) -> llvm::Value* {
        llvm::Value* val = rhs;
        if (!compoundOp.empty()) {
            val = emitArithmetic(*this, compoundOp[0], loadValue(addr, type, ctx), rhs, ctx);
            if (!val) return nullptr;
        }
        val = convertValue(*this, compoundOp.empty() ? expr.get() : nullptr, val, type, ctx);
        return takeOwned(val, type, ctx);
    };

    // 容器元素：由运行时释放旧元素并通知 GC
    auto* subscript = dynamic_cast<ArraySubscriptExpr*>(name.get());
    TypeInfo baseType = subscript ? evaluateExprType(subscript->array.get()) : TypeInfo{};
    if (isContainerType(baseType)) {
        llvm::Value* index = emitIndex(subscript->subscript[0].get(), baseType, ctx);
        llvm::Value* container = subscript->array->codeGen(ctx);
        if (!index || !container) return nullptr;
        llvm::Value* val = newValue(compoundOp.empty() ? nullptr : emitElementPointer(container, baseType, index, ctx));
        if (val) emitElementStore(container, baseType, index, val, ctx);
        return val;
    }

    llvm::Value* owner = nullptr;
    llvm::Value* addr = emitAddress(name.get(), ctx, &owner);
    if (!addr) return nullptr;
    llvm::Value* val = newValue(addr);
    if (val) emitReplace(addr, val, type, owner, ctx);
    return val;
}

// 求值条件并释放其临时值，得到可用于跳转的 i1
static llvm::Value* emitCondition(const BoolExpr& condition, CodeGenContext& ctx)
{
    llvm::Value* val = condition.codeGen(ctx);
    flushTemps(ctx);
    return val;
}

// 在独立的清理作用域中生成语句块，结束后跳转到 next；prologue 用于登记块内变量
static void emitBlock(const StmtList* body, llvm::BasicBlock* next, CodeGenContext& ctx,
                      const std::function<void()>& prologue = {})
{
    ctx.pushCleanupScope();
    if (prologue) prologue();
    if (body) body->codeGen(ctx);
    emitScopeCleanup(ctx);
    ctx.builder.CreateBr(next);
}

static void emitLoopBody(const StmtList* body, llvm::BasicBlock* breakBlock, llvm::BasicBlock* continueBlock,
                         CodeGenContext& ctx, const std::function<void()>& prologue = {})
{
    ctx.loops.push_back({ breakBlock, continueBlock, ctx.cleanupStack.size() });
    emitBlock(body, continueBlock, ctx, prologue);
    ctx.loops.pop_back();
}

// ===== 条件分支语句节点 =====
IfStmt::IfStmt(std::unique_ptr<BoolExpr> condition, std::unique_ptr<StmtList> if_body, std::unique_ptr<StmtList> else_body)
    : condition(std::move(condition))
    , if_body(std::move(if_body))
    , else_body(std::move(else_body)) {}

void IfStmt::print(int indent) const 
{
    std::cout << std::string(indent, ' ') << "if" << std::endl;
    condition->print(indent + 2);
    if_body->print(indent + 2);
    if (else_body) {
        else_body->print(indent + 2);
    }
}

llvm::Value* IfStmt::codeGen(CodeGenContext& ctx) const
{
    auto& b = ctx.builder;
    llvm::Value* cond = emitCondition(*condition, ctx);
    if (!cond) return nullptr;
    llvm::Function* function = b.GetInsertBlock()->getParent();
    auto* thenBlock = llvm::BasicBlock::Create(ctx.context, "if.then", function);
    auto* mergeBlock = llvm::BasicBlock::Create(ctx.context, "if.end", function);
    auto* elseBlock = else_body ? llvm::BasicBlock::Create(ctx.context, "if.else", function) : mergeBlock;
    b.CreateCondBr(cond, thenBlock, elseBlock);

    b.SetInsertPoint(thenBlock);
    emitBlock(if_body.get(), mergeBlock, ctx);
    if (else_body) {
        b.SetInsertPoint(elseBlock);
        emitBlock(else_body.get(), mergeBlock, ctx);
    }
    b.SetInsertPoint(mergeBlock);
    return nullptr;
}

// ===== While循环语句节点 =====
WhileStmt::WhileStmt(std::unique_ptr<BoolExpr> condition, std::unique_ptr<StmtList> loop_body)
    : condition(std::move(condition))
    , loop_body(std::move(loop_body)) {}

void WhileStmt::print(int indent) const 
{
    std::cout << std::string(indent, ' ') << "while" << std::endl;
    condition->print(indent + 2);
    loop_body->print(indent + 2);
}

llvm::Value* WhileStmt::codeGen(CodeGenContext& ctx) const
{
    auto& b = ctx.builder;
    llvm::Function* function = b.GetInsertBlock()->getParent();
    auto* condBlock = llvm::BasicBlock::Create(ctx.context, "while.cond", function);
    auto* bodyBlock = llvm::BasicBlock::Create(ctx.context, "while.body", function);
    auto* afterBlock = llvm::BasicBlock::Create(ctx.context, "while.after", function);

    b.CreateBr(condBlock);
    b.SetInsertPoint(condBlock);
    llvm::Value* cond = emitCondition(*condition, ctx);
    if (!cond) return nullptr;
    b.CreateCondBr(cond, bodyBlock, afterBlock);

    b.SetInsertPoint(bodyBlock);
    emitLoopBody(loop_body.get(), afterBlock, condBlock, ctx);
    b.SetInsertPoint(afterBlock);
    return nullptr;
}

// ===== For循环语句节点 =====
ForStmt::ForStmt(std::unique_ptr<Stmt> init, std::unique_ptr<BoolExpr> condition,
                 std::unique_ptr<Stmt> step, std::unique_ptr<StmtList> loop_body)
    : init(std::move(init))
    , condition(std::move(condition))
    , step(std::move(step))
    , loop_body(std::move(loop_body)) {}

void ForStmt::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "for" << std::endl;
    if (init) init->print(indent + 2);
    condition->print(indent + 2);
    if (step) step->print(indent + 2);
    loop_body->print(indent + 2);
}

llvm::Value* ForStmt::codeGen(CodeGenContext& ctx) const
{
    auto& b = ctx.builder;
    llvm::Function* function = b.GetInsertBlock()->getParent();
    auto* condBlock = llvm::BasicBlock::Create(ctx.context, "for.cond", function);
    auto* bodyBlock = llvm::BasicBlock::Create(ctx.context, "for.body", function);
    auto* stepBlock = llvm::BasicBlock::Create(ctx.context, "for.step", function);
    auto* afterBlock = llvm::BasicBlock::Create(ctx.context, "for.after", function);

    // 循环变量的生命周期覆盖整个循环，但不超出循环
    ctx.pushCleanupScope();
    if (init) init->codeGen(ctx);
    flushTemps(ctx);
    b.CreateBr(condBlock);

    b.SetInsertPoint(condBlock);
    llvm::Value* cond = emitCondition(*condition, ctx);
    if (!cond) return nullptr;
    b.CreateCondBr(cond, bodyBlock, afterBlock);

    b.SetInsertPoint(bodyBlock);
    emitLoopBody(loop_body.get(), afterBlock, stepBlock, ctx);

    b.SetInsertPoint(stepBlock);
    if (step) step->codeGen(ctx);
    flushTemps(ctx);
    b.CreateBr(condBlock);

    b.SetInsertPoint(afterBlock);
    emitScopeCleanup(ctx);
    return nullptr;
}

// ===== Break语句节点 =====
void BreakStmt::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "break" << std::endl;
}

llvm::Value* BreakStmt::codeGen(CodeGenContext& ctx) const
{
    if (ctx.loops.empty()) {
        reportError("break 语句只能在循环内使用");
        return nullptr;
    }
    emitCleanupDownTo(ctx, ctx.loops.back().cleanupDepth);
    ctx.builder.CreateBr(ctx.loops.back().breakBlock);
    // 后续语句不可达，放入独立的块
    ctx.builder.SetInsertPoint(llvm::BasicBlock::Create(ctx.context, "break.dead", ctx.builder.GetInsertBlock()->getParent()));
    return nullptr;
}

// ===== Continue语句节点 =====
void ContinueStmt::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "continue" << std::endl;
}

llvm::Value* ContinueStmt::codeGen(CodeGenContext& ctx) const
{
    if (ctx.loops.empty()) {
        reportError("continue 语句只能在循环内使用");
        return nullptr;
    }
    emitCleanupDownTo(ctx, ctx.loops.back().cleanupDepth);
    ctx.builder.CreateBr(ctx.loops.back().continueBlock);
    // 后续语句不可达，放入独立的块
    ctx.builder.SetInsertPoint(llvm::BasicBlock::Create(ctx.context, "continue.dead", ctx.builder.GetInsertBlock()->getParent()));
    return nullptr;
}

// ===== Return语句节点 (早期 return) =====
ReturnStmt::ReturnStmt(std::unique_ptr<Expr> value)
    : value(std::move(value)) {}

void ReturnStmt::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "return" << std::endl;
    if (value) value->print(indent + 2);
}

llvm::Value* ReturnStmt::codeGen(CodeGenContext& ctx) const
{
    emitReturn(*this, value.get(), ctx);
    return nullptr;
}

// ===== 多变量声明 =====
MultiDeclareStmt::MultiDeclareStmt(std::vector<std::string> names, std::unique_ptr<Expr> expr)
    : names(std::move(names)), expr(std::move(expr)) {}

void MultiDeclareStmt::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "MultiDeclare:";
    for (const auto& name : names) std::cout << ' ' << name;
    std::cout << std::endl;
    expr->print(indent + 2);
}

// 把多值拆成各个元素，每个元素作为独立的临时值，未被接管的在语句结束时释放
static std::vector<llvm::Value*> splitTuple(llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx)
{
    val = takeOwned(val, type, ctx);
    std::vector<llvm::Value*> values;
    for (size_t i = 0; i < type.typeParams.size(); ++i) {
        values.push_back(trackOwned(ctx.builder.CreateExtractValue(val, static_cast<unsigned>(i)), type.typeParams[i], ctx));
    }
    return values;
}

llvm::Value* MultiDeclareStmt::codeGen(CodeGenContext& ctx) const
{
    std::vector<llvm::Value*> values;
    std::vector<TypeInfo> types;
    if (channelTypeInfo.kind == SymbolKind::Channel) {
        // let val, ok = ch.recv();
        ensureContainerRuntimeDeclared(ctx);
        llvm::Value* channel = static_cast<const MethodCallExpr*>(expr.get())->target->codeGen(ctx);
        if (!channel) return nullptr;
        types = { containerElemType(channelTypeInfo), TypeInfo{ SymbolKind::Int, {} } };
        llvm::AllocaInst* slot = createEntryAlloca(ctx, typeInfoToLLVMValueType(types[0], ctx.context), "recv.elem");
        llvm::Value* ok = ctx.builder.CreateCall(ctx.module.getFunction("vlang_channel_recv_ok"), { channel, slot });
        if (types[0].pointerLevel > 0) markGCTemps(ctx);
        values = { trackOwned(loadValue(slot, types[0], ctx), types[0], ctx), ok };
    } else {
        llvm::Value* val = expr->codeGen(ctx);
        const TypeInfo type = evaluateExprType(expr.get());
        if (!val || !isTupleType(type)) return nullptr; // let _ = f(); 只丢弃结果
        if (names.size() == 1) return nullptr;
        values = splitTuple(val, type, ctx);
        types = type.typeParams;
    }

    for (size_t i = 0; i < names.size(); ++i) {
        if (names[i] == "_") continue;
        SymbolInfo* symbol = scope->lookupLocal(names[i]);
        if (!symbol) return nullptr;
        llvm::Value* val = takeOwned(values[i], types[i], ctx);
        if (isNew[i]) {
            symbol->addr = createEntryAlloca(ctx, val->getType(), names[i]);
            ctx.builder.CreateStore(val, symbol->addr);
            bindVariable(symbol->addr, types[i], ctx);
        } else {
            emitReplace(symbol->addr, val, types[i], symbol->owner, ctx);
        }
    }
    return nullptr;
}

// ===== 多变量赋值 =====
MultiAssignStmt::MultiAssignStmt(std::vector<std::unique_ptr<Expr>> targets, std::unique_ptr<Expr> expr)
    : targets(std::move(targets)), expr(std::move(expr)) {}

void MultiAssignStmt::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "MultiAssign" << std::endl;
    for (const auto& target : targets) {
        if (target) target->print(indent + 2);
    }
    expr->print(indent + 2);
}

// 把 val 写入左值 target，val 的来源类型为 source
static bool assignTo(const ASTNode& node, const Expr* target, llvm::Value* val, const TypeInfo& source, CodeGenContext& ctx)
{
    const TypeInfo type = evaluateExprType(target);
    auto own = [&]() -> llvm::Value* {
        return takeOwned(convertValue(node, source, val, type, ctx), type, ctx);
    };
    if (auto* subscript = dynamic_cast<const ArraySubscriptExpr*>(target)) {
        const TypeInfo baseType = evaluateExprType(subscript->array.get());
        if (isContainerType(baseType)) {
            llvm::Value* index = emitIndex(subscript->subscript[0].get(), baseType, ctx);
            llvm::Value* container = subscript->array->codeGen(ctx);
            llvm::Value* owned = index && container ? own() : nullptr;
            if (owned) emitElementStore(container, baseType, index, owned, ctx);
            return owned != nullptr;
        }
    }
    llvm::Value* owner = nullptr;
    llvm::Value* addr = emitAddress(target, ctx, &owner);
    llvm::Value* owned = addr ? own() : nullptr;
    if (owned) emitReplace(addr, owned, type, owner, ctx);
    return owned != nullptr;
}

llvm::Value* MultiAssignStmt::codeGen(CodeGenContext& ctx) const
{
    llvm::Value* val = expr->codeGen(ctx);
    const TypeInfo type = evaluateExprType(expr.get());
    if (!val || !isTupleType(type)) return nullptr;
    std::vector<llvm::Value*> values = splitTuple(val, type, ctx);
    for (size_t i = 0; i < targets.size(); ++i) {
        // 写入前面的目标可能覆盖后面的值唯一的引用，因此先登记为临时根
        if (isGCPointerType(type.typeParams[i]) && !llvm::isa<llvm::Constant>(values[i])) {
            markGCTemps(ctx);
            ctx.builder.CreateCall(runtimeFn(ctx, "vlang_gc_temp_push", ctx.builder.getVoidTy(), { ctx.builder.getPtrTy() }), { values[i] });
        }
    }
    for (size_t i = 0; i < targets.size(); ++i) {
        if (targets[i] && !assignTo(*this, targets[i].get(), values[i], type.typeParams[i], ctx)) return nullptr;
    }
    return nullptr;
}

// ===== defer =====
DeferStmt::DeferStmt(std::unique_ptr<StmtList> body) : body(std::move(body)) {}

void DeferStmt::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Defer" << std::endl;
    body->print(indent + 2);
}

llvm::Value* DeferStmt::codeGen(CodeGenContext& ctx) const
{
    ctx.cleanupStack.back().push_back({ nullptr, CleanupKind::Defer, "", this });
    return nullptr;
}

void DeferStmt::run(CodeGenContext& ctx) const
{
    ctx.pushCleanupScope();
    body->codeGen(ctx);
    emitScopeCleanup(ctx);
}

// ===== ForRangeChannel 语句 =====
ForRangeChannelStmt::ForRangeChannelStmt(const std::string& valName,
                                         std::unique_ptr<Expr> channel,
                                         std::unique_ptr<StmtList> body)
    : valName(valName), channel(std::move(channel)), body(std::move(body)) {}

void ForRangeChannelStmt::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "ForRangeChannel: " << valName << std::endl;
    channel->print(indent + 2);
    body->print(indent + 2);
}

// 求值 channel 表达式并在当前清理作用域内持有一个引用，返回保存它的变量
static llvm::Value* holdChannel(const Expr* channel, const TypeInfo& type, CodeGenContext& ctx)
{
    llvm::Value* ptr = takeOwned(channel->codeGen(ctx), type, ctx);
    if (!ptr) return nullptr;
    llvm::AllocaInst* slot = createEntryAlloca(ctx, ptr->getType(), "ch.held");
    ctx.builder.CreateStore(ptr, slot);
    bindVariable(slot, type, ctx);
    return slot;
}

llvm::Value* ForRangeChannelStmt::codeGen(CodeGenContext& ctx) const
{
    ensureContainerRuntimeDeclared(ctx);
    auto& b = ctx.builder;
    llvm::Function* function = b.GetInsertBlock()->getParent();
    auto* condBlock = llvm::BasicBlock::Create(ctx.context, "forch.cond", function);
    auto* bodyBlock = llvm::BasicBlock::Create(ctx.context, "forch.body", function);
    auto* afterBlock = llvm::BasicBlock::Create(ctx.context, "forch.after", function);

    ctx.pushCleanupScope();
    llvm::Value* channelSlot = holdChannel(channel.get(), channelTypeInfo, ctx);
    if (!channelSlot) return nullptr;
    flushTemps(ctx);
    TypeInfo elem = containerElemType(channelTypeInfo);
    llvm::AllocaInst* val = createEntryAlloca(ctx, typeInfoToLLVMValueType(elem, ctx.context), valName);
    loopBodyScope->lookupLocal(valName)->addr = val;
    b.CreateBr(condBlock);

    // 关闭且取空时退出；此时得到的是零值，无需释放
    b.SetInsertPoint(condBlock);
    llvm::Value* ok = b.CreateCall(ctx.module.getFunction("vlang_channel_recv_ok"),
                                   { b.CreateLoad(b.getPtrTy(), channelSlot), val }, "forch.ok");
    b.CreateCondBr(b.CreateIsNotNull(ok), bodyBlock, afterBlock);

    b.SetInsertPoint(bodyBlock);
    emitLoopBody(body.get(), afterBlock, condBlock, ctx, [&] {
        bindVariable(val, elem, ctx);
        if (elem.pointerLevel > 0) markGCTemps(ctx);
        flushTemps(ctx);
    });

    b.SetInsertPoint(afterBlock);
    emitScopeCleanup(ctx);
    return nullptr;
}

// ===== 输入语句节点 =====
InputStmt::InputStmt(std::vector<std::unique_ptr<Expr>> idents)
    : idents(std::move(idents)) {}

void InputStmt::print(int indent) const 
{
    std::cout << std::string(indent, ' ') << "Input" << std::endl;
    for (const auto& ident: idents) {
        ident->print(indent + 2);
    }
}

// 把 scanf 能直接写入的临时变量与目标变量关联：bool / byte 比 %d 写入的宽度窄，须经 int 中转
struct ScanTarget {
    llvm::Value* addr;
    TypeInfo type;
    llvm::AllocaInst* tmp;
};

static ScanTarget prepareScanTarget(const Expr* expr, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    ScanTarget target{ emitAddress(expr, ctx), evaluateExprType(expr), nullptr };
    if (!target.addr) return target;
    if (target.type.kind != SymbolKind::Int && target.type.kind != SymbolKind::Float) {
        expr->reportError("此处仅支持输入数值变量");
        target.addr = nullptr;
        return target;
    }
    llvm::Type* valueType = typeInfoToLLVMValueType(target.type, ctx.context);
    bool narrow = valueType->isIntegerTy() && valueType->getIntegerBitWidth() < 32;
    llvm::Type* tmpType = narrow ? b.getInt32Ty() : valueType;
    target.tmp = createEntryAlloca(ctx, tmpType, "scan.tmp");
    // 输入失败时保留原值
    b.CreateStore(castValueToType(b.CreateLoad(valueType, target.addr), tmpType, ctx), target.tmp);
    return target;
}

static void finishScanTarget(const ScanTarget& target, CodeGenContext& ctx)
{
    llvm::Value* val = ctx.builder.CreateLoad(target.tmp->getAllocatedType(), target.tmp);
    ctx.builder.CreateStore(castValueToType(val, typeInfoToLLVMValueType(target.type, ctx.context), ctx), target.addr);
}

llvm::Value* InputStmt::codeGen(CodeGenContext& ctx) const
{
    auto& b = ctx.builder;
    llvm::Function* scanfFunc = ctx.module.getFunction("scanf");
    for (const auto& expr : idents) {
        TypeInfo type = evaluateExprType(expr.get());
        if (isStringType(type)) {
            // 读取一个以空白分隔的单词；读取失败得到空串
            ensureStringRuntimeDeclared(ctx);
            llvm::Value* addr = emitAddress(expr.get(), ctx);
            if (!addr) return nullptr;
            llvm::Value* buf = b.CreateCall(ctx.module.getFunction("malloc"), { b.getInt64(1024) }, "input.buf");
            b.CreateStore(b.getInt8(0), buf);
            b.CreateCall(scanfFunc, { b.CreateGlobalString("%1023s"), buf });
            llvm::Value* len = b.CreateTrunc(b.CreateCall(ctx.module.getFunction("strlen"), { buf }), b.getInt32Ty());
            emitReplace(addr, buildString(len, buf, ctx), type, nullptr, ctx);
            continue;
        }
        ScanTarget target = prepareScanTarget(expr.get(), ctx);
        if (!target.addr) return nullptr;
        const char* format = type.kind == SymbolKind::Float ? "%f" : type.intBits == 64 ? "%lld" : "%d";
        b.CreateCall(scanfFunc, { b.CreateGlobalString(format), target.tmp });
        finishScanTarget(target, ctx);
    }
    return nullptr;
}

// ===== 输出语句节点 =====
OutputStmt::OutputStmt(std::vector<std::unique_ptr<Expr>> idents)
    : idents(std::move(idents)) {}

OutputStmt::OutputStmt(std::unique_ptr<ArgList> args)
    : idents(std::move(args->args)) {}

void OutputStmt::print(int indent) const 
{
    std::cout << std::string(indent, ' ') << "Output" << std::endl;
    for (const auto& ident: idents) {
        ident->print(indent + 2);
    }
}

// 求值表达式列表，保证先求值的借用值在后续求值期间有效
static bool emitValueList(const std::vector<std::unique_ptr<Expr>>& exprs, std::vector<llvm::Value*>& out, CodeGenContext& ctx)
{
    for (size_t i = 0; i < exprs.size(); ++i) {
        llvm::Value* val = exprs[i]->codeGen(ctx);
        if (!val) return false;
        bool laterMayRun = std::any_of(exprs.begin() + static_cast<std::ptrdiff_t>(i) + 1, exprs.end(),
                                       [](const auto& e) { return mayRunCode(e.get()); });
        out.push_back(stabilize(val, exprs[i].get(), laterMayRun, ctx));
    }
    return true;
}

// 转换为可传给 printf 可变参数的值：字符串取 char*，窄整数提升为 int，float 提升为 double
static llvm::Value* toVararg(llvm::Value* val, CodeGenContext& ctx)
{
    llvm::Type* ty = val->getType();
    if (ty == getVlangStringType(ctx.context)) return stringData(val, ctx);
    if (ty->isFloatTy()) return ctx.builder.CreateFPExt(val, ctx.builder.getDoubleTy());
    if (ty->isIntegerTy() && ty->getIntegerBitWidth() < 32) return castValueToType(val, ctx.builder.getInt32Ty(), ctx);
    return val;
}

llvm::Value* OutputStmt::codeGen(CodeGenContext& ctx) const
{
    std::vector<llvm::Value*> values;
    if (!emitValueList(idents, values, ctx)) return nullptr;

    std::string format;
    std::vector<llvm::Value*> printfArgs;
    for (auto* val : values) {
        if (!format.empty()) format += " ";
        bool isString = val->getType() == getVlangStringType(ctx.context);
        if (val->getType()->isAggregateType() && !isString) {
            reportError("output 不支持输出类实例");
            return nullptr;
        }
        val = toVararg(val, ctx);
        if (val->getType()->isPointerTy() && !isString) val = castValueToType(val, ctx.builder.getInt32Ty(), ctx);
        format += isString ? "%s" : val->getType()->isDoubleTy() ? "%f" : val->getType()->isIntegerTy(64) ? "%lld" : "%d";
        printfArgs.push_back(val);
    }
    if (format.empty()) return nullptr;
    printfArgs.insert(printfArgs.begin(), ctx.builder.CreateGlobalString(format + "\n"));
    ctx.builder.CreateCall(ctx.module.getFunction("printf"), printfArgs);
    return nullptr;
}

// ===== printf 语句（C 风格格式化输出） =====
PrintfStmt::PrintfStmt(std::unique_ptr<ArgList> args)
    : idents(std::move(args->args)) {}

void PrintfStmt::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Printf" << std::endl;
    for (const auto& ident: idents) {
        ident->print(indent + 2);
    }
}

llvm::Value* PrintfStmt::codeGen(CodeGenContext& ctx) const
{
    std::vector<llvm::Value*> values;
    if (idents.empty() || !emitValueList(idents, values, ctx)) return nullptr;
    for (auto*& val : values) {
        val = toVararg(val, ctx);
        if (val->getType()->isAggregateType()) {
            reportError("printf 不支持输出类实例");
            return nullptr;
        }
    }
    if (!values[0]->getType()->isPointerTy()) {
        reportError("printf 的第一个参数必须是格式字符串");
        return nullptr;
    }
    ctx.builder.CreateCall(ctx.module.getFunction("printf"), values);
    return nullptr;
}

// ===== scanf 语句（C 风格格式化输入） =====
ScanfStmt::ScanfStmt(std::unique_ptr<ArgList> args)
    : idents(std::move(args->args)) {}

void ScanfStmt::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Scanf" << std::endl;
    for (const auto& ident: idents) {
        ident->print(indent + 2);
    }
}

llvm::Value* ScanfStmt::codeGen(CodeGenContext& ctx) const
{
    if (idents.empty()) return nullptr;
    llvm::Value* format = idents[0]->codeGen(ctx);
    if (!format) return nullptr;
    if (format->getType() != getVlangStringType(ctx.context)) {
        reportError("scanf 的第一个参数必须是格式字符串");
        return nullptr;
    }
    std::vector<llvm::Value*> scanfArgs{ stringData(format, ctx) };
    std::vector<ScanTarget> targets;
    for (size_t i = 1; i < idents.size(); i++) {
        targets.push_back(prepareScanTarget(idents[i].get(), ctx));
        if (!targets.back().addr) return nullptr;
        scanfArgs.push_back(targets.back().tmp);
    }
    ctx.builder.CreateCall(ctx.module.getFunction("scanf"), scanfArgs);
    for (const auto& target : targets) finishScanTarget(target, ctx);
    return nullptr;
}

// ===== delete 语句 =====
DeleteStmt::DeleteStmt(std::unique_ptr<Expr> target)
    : target(std::move(target)) {}

void DeleteStmt::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "DeleteStmt" << std::endl;
    if (target) target->print(indent + 2);
}

llvm::Value* DeleteStmt::codeGen(CodeGenContext& ctx) const
{
    if (!isGCPointerType(evaluateExprType(target.get()))) {
        reportError("delete 目标必须是指针");
        return nullptr;
    }
    // 左值只求值一次，释放后置空，避免悬挂指针
    auto& b = ctx.builder;
    llvm::Value* addr = isLValue(target.get()) ? emitAddress(target.get(), ctx) : nullptr;
    llvm::Value* ptr = addr ? b.CreateLoad(b.getPtrTy(), addr) : target->codeGen(ctx);
    if (!ptr) return nullptr;
    if (addr) b.CreateStore(llvm::ConstantPointerNull::get(b.getPtrTy()), addr);
    b.CreateCall(runtimeFn(ctx, "vlang_gc_free", b.getVoidTy(), { b.getPtrTy() }), { ptr });
    return nullptr;
}

// ===== Select 语句 =====
SelectStmt::SelectStmt(std::vector<std::unique_ptr<SelectCase>> cases)
    : cases(std::move(cases)) {}

void SelectStmt::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Select" << std::endl;
    for (auto& c : cases) {
        std::string kindStr;
        switch (c->kind) {
            case SelectCaseKind::Recv: kindStr = "Recv(" + c->recvVarName + ")"; break;
            case SelectCaseKind::Send: kindStr = "Send"; break;
            case SelectCaseKind::Default: kindStr = "Default"; break;
        }
        std::cout << std::string(indent + 2, ' ') << "Case: " << kindStr << std::endl;
        if (c->channel) c->channel->print(indent + 4);
        if (c->sendValue) c->sendValue->print(indent + 4);
        if (c->body) c->body->print(indent + 4);
    }
}

llvm::Value* SelectStmt::codeGen(CodeGenContext& ctx) const
{
    ensureContainerRuntimeDeclared(ctx);
    auto& b = ctx.builder;
    auto* i32Ty = b.getInt32Ty();
    auto* ptrTy = b.getPtrTy();
    llvm::Function* function = b.GetInsertBlock()->getParent();
    auto newBlock = [&](const std::string& name) { return llvm::BasicBlock::Create(ctx.context, name, function); };

    // 1. channel 与待发送的值按书写顺序各求值一次
    ctx.pushCleanupScope();
    const SelectCase* defaultCase = nullptr;
    std::vector<llvm::Value*> channels(cases.size()), buffers(cases.size());
    for (size_t i = 0; i < cases.size(); ++i) {
        const SelectCase& c = *cases[i];
        if (c.kind == SelectCaseKind::Default) {
            defaultCase = &c;
            continue;
        }
        channels[i] = holdChannel(c.channel.get(), c.channelTypeInfo, ctx);
        if (!channels[i]) return nullptr;
        TypeInfo elem = containerElemType(c.channelTypeInfo);
        buffers[i] = createEntryAlloca(ctx, typeInfoToLLVMValueType(elem, ctx.context), "select.elem");
        if (c.kind == SelectCaseKind::Send) {
            llvm::Value* val = c.sendValue->codeGen(ctx);
            val = takeOwned(convertValue(*this, c.sendValue.get(), val, elem, ctx), elem, ctx);
            if (!val) return nullptr;
            b.CreateStore(val, buffers[i]);
            bindVariable(buffers[i], elem, ctx); // 未发送的值随作用域释放
        }
        flushTemps(ctx);
    }
    llvm::AllocaInst* round = createEntryAlloca(ctx, i32Ty, "select.round");
    b.CreateStore(b.getInt32(0), round);

    // 2. 逐个尝试；全部未就绪时执行 default，或退避后重试
    auto* loopBlock = newBlock("select.loop");
    auto* afterBlock = newBlock("select.after");
    b.CreateBr(loopBlock);
    b.SetInsertPoint(loopBlock);
    for (size_t i = 0; i < cases.size(); ++i) {
        const SelectCase& c = *cases[i];
        if (c.kind == SelectCaseKind::Default) continue;
        const TypeInfo elem = containerElemType(c.channelTypeInfo);
        const bool isRecv = c.kind == SelectCaseKind::Recv;
        std::vector<llvm::Value*> tryArgs{ b.CreateLoad(ptrTy, channels[i]), buffers[i] };
        llvm::Value* ready = nullptr;
        if (isRecv) {
            ready = b.CreateCall(ctx.module.getFunction("vlang_channel_try_recv"), tryArgs);
        } else if (defaultCase) {
            ready = b.CreateCall(ctx.module.getFunction("vlang_channel_try_send"), tryArgs);
        } else {
            tryArgs.push_back(b.CreateLoad(i32Ty, round));
            ready = b.CreateCall(runtimeFn(ctx, "vlang_channel_select_send", i32Ty, { ptrTy, ptrTy, i32Ty }), tryArgs);
        }
        auto* bodyBlock = newBlock("select.body." + std::to_string(i));
        auto* nextBlock = newBlock("select.next." + std::to_string(i));
        b.CreateCondBr(b.CreateIsNotNull(ready), bodyBlock, nextBlock);

        b.SetInsertPoint(bodyBlock);
        if (!isRecv && ownsResource(elem)) {
            // 所有权已转移给 channel
            b.CreateStore(llvm::Constant::getNullValue(typeInfoToLLVMValueType(elem, ctx.context)), buffers[i]);
        }
        emitBlock(c.body.get(), afterBlock, ctx, [&] {
            if (!isRecv) return;
            c.bodyScope->lookupLocal(c.recvVarName)->addr = buffers[i];
            bindVariable(buffers[i], elem, ctx);
            if (elem.pointerLevel > 0) markGCTemps(ctx);
            flushTemps(ctx);
        });
        b.SetInsertPoint(nextBlock);
    }
    if (defaultCase) {
        emitBlock(defaultCase->body.get(), afterBlock, ctx);
    } else {
        llvm::Value* current = b.CreateLoad(i32Ty, round);
        b.CreateCall(runtimeFn(ctx, "vlang_select_idle", b.getVoidTy(), { i32Ty }), { current });
        b.CreateStore(b.CreateAdd(current, b.getInt32(1)), round);
        b.CreateBr(loopBlock);
    }

    b.SetInsertPoint(afterBlock);
    emitScopeCleanup(ctx);
    return nullptr;
}
