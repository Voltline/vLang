#include "ast.h"
#include "debuginfo.h"
#include "codegen_utils.h"
#include "errorReporter.h"
#include <llvm/IR/Type.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/InlineAsm.h>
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
    // 编译期常量直接内联为常量值，不占用运行期栈空间
    if (symbol->isConst && symbol->hasConstValue) {
        return nullptr;
    }

    llvm::Value* init = nullptr;
    if (expr) {
        init = emitConvertedValue(*this, expr.get(), type, ctx);
        if (!init) return nullptr;
        init = takeOwnedFrom(expr.get(), init, type, ctx);
    }
    llvm::AllocaInst* alloca = createEntryAlloca(ctx, valueType, name->ident);
    if (init) ctx.builder.CreateStore(init, alloca);
    else emitDefaultInit(alloca, type, ctx);
    symbol->addr = alloca;
    bindVariable(alloca, type, ctx);
    debugDeclareVariable(ctx, name->ident, alloca, type, this);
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
    if (auto* id = dynamic_cast<const IdentExpr*>(name.get()); id && id->ident == "_") {
        return expr->codeGen(ctx);
    }
    if (overload && dynamic_cast<const ArraySubscriptExpr*>(name.get())) {
        return overload->codeGen(ctx); // x[i] = v → x.operator[]=(i, v)；复合赋值的值是 compoundValue
    }
    if (overload) {
        // a += b → a = a.operator+(b)；左侧不含调用（语义分析已检查），重复求值它的地址没有副作用
        const TypeInfo type = evaluateExprType(name.get());
        llvm::Value* val = overload->codeGen(ctx);
        if (!val) return nullptr;
        val = takeOwned(convertValue(*this, nullptr, val, type, ctx), type, ctx);
        llvm::Value* owner = nullptr;
        llvm::Value* addr = emitAddress(name.get(), ctx, &owner);
        if (!addr || !val) return nullptr;
        emitReplace(addr, val, type, owner, ctx);
        return val;
    }
    const TypeInfo type = evaluateExprType(name.get());
    // extern "C" func：函数名、匿名函数在这里就转成 C 函数指针
    const bool toCFunc = isCFuncType(type) && compoundOp.empty();
    llvm::Value* rhs = toCFunc ? emitConvertedValue(*this, expr.get(), type, ctx)
        : (isDoubleType(type) && isPromotableToDouble(expr.get()))
        ? emitExprAsDouble(expr.get(), ctx) : expr->codeGen(ctx);
    if (!rhs) {
        reportError("赋值右侧表达式生成失败");
        return nullptr;
    }
    rhs = stabilize(rhs, expr.get(), mayRunCode(name.get()), ctx);

    // 由旧值与右侧得到拥有型的新值；addr 仅用于复合赋值读取旧值
    auto newValue = [&](llvm::Value* addr) -> llvm::Value* {
        llvm::Value* val = rhs;
        if (!compoundOp.empty()) {
            val = emitArithmetic(*this, compoundOp[0], loadValue(addr, type, ctx), rhs,
                                 type, evaluateExprType(expr.get()), ctx);
            if (!val) return nullptr;
        }
        const Expr* source = compoundOp.empty() && !toCFunc ? expr.get() : nullptr;
        val = convertValue(*this, source, val, type, ctx);
        return source ? takeOwnedFrom(source, val, type, ctx) : takeOwned(val, type, ctx);
    };

    // 字符串 +=：把旧值交给 vlang_string_append，唯一持有时原地追加
    auto* subscript = dynamic_cast<ArraySubscriptExpr*>(name.get());
    TypeInfo baseType = subscript ? evaluateExprType(subscript->array.get()) : TypeInfo{};
    if (compoundOp == "+" && isStringType(type) && !isContainerType(baseType)) {
        llvm::Value* addr = emitAddress(name.get(), ctx);
        llvm::Value* piece = convertValue(*this, expr.get(), rhs, type, ctx);
        if (!addr || !piece) return nullptr;
        auto& b = ctx.builder;
        llvm::Value* old = b.CreateLoad(b.getPtrTy(), addr, "old.str");
        b.CreateStore(llvm::ConstantPointerNull::get(b.getPtrTy()), addr);
        llvm::Value* result = b.CreateCall(runtimeFn(ctx, "vlang_string_append", b.getPtrTy(), { b.getPtrTy(), b.getPtrTy() }),
                                           { old, piece }, "str.append");
        b.CreateStore(result, addr);
        return result;
    }

    // 容器元素：由运行时在写入后释放旧元素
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
    if (asyncFinish) {
        // async：先交出结果，再像没有返回值一样离开（清理局部变量、释放帧）
        if (!asyncFinish->codeGen(ctx)) return nullptr;
        emitReturn(*this, nullptr, ctx);
        return nullptr;
    }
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
        types[1].intBits = 1;
        llvm::AllocaInst* slot = createEntryAlloca(ctx, typeInfoToLLVMValueType(types[0], ctx.context), "recv.elem");
        llvm::Value* ok = ctx.builder.CreateCall(ctx.module.getFunction("vlang_channel_recv_ok"), { channel, slot });
        values = { trackOwned(loadValue(slot, types[0], ctx), types[0], ctx), ctx.builder.CreateIsNotNull(ok) };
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
            debugDeclareVariable(ctx, names[i], symbol->addr, types[i], this);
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
    // 各元素已是本语句的临时值：写入前面的目标不会释放后面的值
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
    ctx.cleanupStack.back().push_back({ nullptr, CleanupKind::Defer, TypeInfo{}, this });
    return nullptr;
}

void DeferStmt::run(CodeGenContext& ctx) const
{
    ctx.pushCleanupScope();
    body->codeGen(ctx);
    emitScopeCleanup(ctx);
}

// ===== for x in ... 语句 =====
ForInStmt::ForInStmt(const std::string& valName, std::unique_ptr<Expr> iterable, std::unique_ptr<StmtList> body)
    : valName(valName), iterable(std::move(iterable)), body(std::move(body)) {}

void ForInStmt::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "ForIn(" << valName << ")" << std::endl;
    iterable->print(indent + 2);
    body->print(indent + 2);
}

// 求值容器、字符串或 channel 并在当前清理作用域内持有一个引用，返回保存它的变量
static llvm::AllocaInst* holdValue(const Expr* expr, const TypeInfo& type, CodeGenContext& ctx)
{
    llvm::Value* ptr = takeOwned(expr->codeGen(ctx), type, ctx);
    if (!ptr) return nullptr;
    llvm::AllocaInst* slot = createEntryAlloca(ctx, ptr->getType(), "held");
    ctx.builder.CreateStore(ptr, slot);
    bindVariable(slot, type, ctx);
    return slot;
}

// 纯编译期标量常量表达式（不含控制流与副作用），用于 for-in 字面量放入常量全局数组
static bool isPureScalarConstExpr(const Expr* expr)
{
    if (!expr) return false;
    if (auto* ref = dynamic_cast<const ExprRef*>(expr)) return isPureScalarConstExpr(ref->target);
    if (dynamic_cast<const NumberExpr*>(expr) || dynamic_cast<const FloatNumberExpr*>(expr)) return true;
    if (auto* id = dynamic_cast<const IdentExpr*>(expr)) {
        const SymbolInfo* sym = identSymbol(id);
        return sym && sym->isConst && sym->hasConstValue && sym->kind != SymbolKind::String;
    }
    if (auto* mem = dynamic_cast<const MemberAccessExpr*>(expr)) {
        return mem->symbol && mem->symbol->isConst && mem->symbol->hasConstValue && mem->symbol->kind != SymbolKind::String;
    }
    if (auto* u = dynamic_cast<const UnaryExpr*>(expr)) {
        return !u->overload && (u->op == '+' || u->op == '-' || u->op == '~') && isPureScalarConstExpr(u->rhs.get());
    }
    return false;
}

// for (i, m) in simd<T>.steps(n)：i 从 0 起，每轮走这一轮的通道数，直到 n
static llvm::Value* emitSimdSteps(const ForInStmt& s, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    const auto* steps = static_cast<const SimdExpr*>(s.iterable.get());
    llvm::Value* n = steps->args->args[0]->codeGen(ctx);
    if (!n) return nullptr;
    n = b.CreateSExtOrTrunc(n, b.getInt64Ty());
    n = b.CreateSelect(b.CreateICmpSLT(n, b.getInt64(0)), b.getInt64(0), n, "steps.n");
    flushTemps(ctx);
    llvm::Function* function = b.GetInsertBlock()->getParent();
    auto* condBlock = llvm::BasicBlock::Create(ctx.context, "steps.cond", function);
    auto* bodyBlock = llvm::BasicBlock::Create(ctx.context, "steps.body", function);
    auto* afterBlock = llvm::BasicBlock::Create(ctx.context, "steps.after", function);
    ctx.pushCleanupScope();
    SymbolInfo* iSym = s.loopBodyScope->lookupLocal(s.valName);
    SymbolInfo* mSym = s.loopBodyScope->lookupLocal(s.maskName);
    llvm::Type* maskTy = llvm::VectorType::get(b.getInt1Ty(), simdCount(steps->type));
    TypeInfo iType{ SymbolKind::Int, {}, 0 };
    iType.intBits = 64;
    llvm::AllocaInst* iSlot = createEntryAlloca(ctx, b.getInt64Ty(), s.valName);
    llvm::AllocaInst* mSlot = createEntryAlloca(ctx, maskTy, s.maskName);
    iSym->addr = iSlot;
    mSym->addr = mSlot;
    debugDeclareVariable(ctx, s.valName, iSlot, iType, &s);
    llvm::AllocaInst* position = createEntryAlloca(ctx, b.getInt64Ty(), "steps.pos");
    b.CreateStore(b.getInt64(0), position);
    b.CreateBr(condBlock);

    b.SetInsertPoint(condBlock);
    llvm::Value* i = b.CreateLoad(b.getInt64Ty(), position, "steps.i");
    b.CreateCondBr(b.CreateICmpSLT(i, n), bodyBlock, afterBlock);

    b.SetInsertPoint(bodyBlock);
    emitLoopBody(s.body.get(), afterBlock, condBlock, ctx, [&] {
        llvm::Value *mask = nullptr, *len = nullptr;
        simdStep(steps->type, i, n, s.evl, ctx, mask, len);
        b.CreateStore(i, iSlot);
        b.CreateStore(mask, mSlot);
        b.CreateStore(b.CreateAdd(i, b.CreateZExt(len, b.getInt64Ty())), position);
        ctx.simdStepLen[mSym] = len;
        ctx.simdStepEvl[mSym] = s.evl;
    });
    ctx.simdStepLen.erase(mSym);
    ctx.simdStepEvl.erase(mSym);

    b.SetInsertPoint(afterBlock);
    emitScopeCleanup(ctx);
    return nullptr;
}

llvm::Value* ForInStmt::codeGen(CodeGenContext& ctx) const
{
    if (!maskName.empty()) return emitSimdSteps(*this, ctx);
    ensureContainerRuntimeDeclared(ctx);
    auto& b = ctx.builder;
    llvm::Function* function = b.GetInsertBlock()->getParent();
    auto* condBlock = llvm::BasicBlock::Create(ctx.context, "forin.cond", function);
    auto* bodyBlock = llvm::BasicBlock::Create(ctx.context, "forin.body", function);
    auto* afterBlock = llvm::BasicBlock::Create(ctx.context, "forin.after", function);

    ctx.pushCleanupScope();
    llvm::AllocaInst* source = nullptr;
    llvm::Value* arrayPtr = nullptr;
    llvm::Type* arrayTy = nullptr;
    if (iterableType.kind == SymbolKind::Array && !ownsResource(elemType)) {
        if (auto* list = dynamic_cast<const ListExpr*>(iterable.get()); list && !list->elements.empty()) {
            bool allConst = true;
            for (const auto& e : list->elements) {
                if (!isPureScalarConstExpr(e.get())) { allConst = false; break; }
            }
            if (allConst) {
                std::vector<llvm::Constant*> consts;
                consts.reserve(list->elements.size());
                for (const auto& e : list->elements) {
                    llvm::Value* v = emitConvertedValue(*e, e.get(), elemType, ctx);
                    auto* c = llvm::dyn_cast_or_null<llvm::Constant>(v);
                    if (!c) { allConst = false; break; }
                    consts.push_back(c);
                }
                if (allConst) {
                    auto* llvmArrTy = llvm::cast<llvm::ArrayType>(typeInfoToLLVMValueType(iterableType, ctx.context));
                    auto* init = llvm::ConstantArray::get(llvmArrTy, consts);
                    auto* gv = new llvm::GlobalVariable(ctx.module, llvmArrTy, true,
                                                        llvm::GlobalValue::PrivateLinkage, init, ".forin.lit");
                    gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
                    arrayPtr = gv;
                    arrayTy = llvmArrTy;
                }
            }
        }
    }
    if (!arrayPtr) {
        source = holdValue(iterable.get(), iterableType, ctx);
        if (!source) return nullptr;
        if (iterableType.kind == SymbolKind::Array) {
            arrayPtr = source;
            arrayTy = source->getAllocatedType();
        }
    }
    flushTemps(ctx);
    llvm::AllocaInst* val = createEntryAlloca(ctx, typeInfoToLLVMValueType(elemType, ctx.context), valName);
    SymbolInfo* valSymbol = loopBodyScope->lookupLocal(valName);
    valSymbol->addr = val;
    // 循环体不改写任何已有对象（不改容器、字段、外层变量，也不调用会这样做的函数）时，
    // 元素在这一轮里一直由容器持有：循环变量直接借用，不必每轮 retain/release
    const bool borrowElem = iterableType.kind != SymbolKind::Channel && iterableType.kind != SymbolKind::Map
        && ownsResource(elemType) && !valSymbol->escapes && !valSymbol->isAssigned
        && keepsCallerObjects(body.get());
    debugDeclareVariable(ctx, valName, val, elemType, this);
    llvm::AllocaInst* position = createEntryAlloca(ctx, b.getInt64Ty(), "forin.pos");
    b.CreateStore(b.getInt64(0), position);
    b.CreateBr(condBlock);

    b.SetInsertPoint(condBlock);
    llvm::Value* held = arrayPtr ? nullptr : b.CreateLoad(source->getAllocatedType(), source);
    llvm::Value* index = b.CreateLoad(b.getInt64Ty(), position);
    const bool isChannel = iterableType.kind == SymbolKind::Channel;
    llvm::Value* more = nullptr;
    llvm::Value* key = nullptr;
    if (isChannel) {
        // 关闭且取空时退出；此时得到的是零值，无需释放
        more = b.CreateIsNotNull(b.CreateCall(ctx.module.getFunction("vlang_channel_recv_ok"), { held, val }));
    } else if (iterableType.kind == SymbolKind::Map) {
        key = b.CreateCall(runtimeFn(ctx, "vlang_map_next", b.getPtrTy(), { b.getPtrTy(), b.getPtrTy() }), { held, position }, "map.key");
        more = b.CreateIsNotNull(key);
    } else if (arrayPtr) {
        llvm::Value* length = b.getInt64(iterableType.dims.empty() ? 0 : static_cast<uint64_t>(iterableType.dims[0]));
        more = b.CreateICmpSLT(index, length);
    } else if (isSpanType(iterableType)) {
        llvm::Value* length = b.CreateExtractValue(held, 1, "span.len");
        more = b.CreateICmpSLT(index, length);
    } else {
        // 每轮重新取长度：循环体可以增删元素
        llvm::Value* length = isStringType(iterableType)
            ? b.CreateSExt(stringLen(held, ctx), b.getInt64Ty())
            : b.CreateCall(ctx.module.getFunction(iterableType.kind == SymbolKind::Deque ? "vlang_deque_len" : "vlang_vector_len"), { held });
        more = b.CreateICmpSLT(index, length);
    }
    b.CreateCondBr(more, bodyBlock, afterBlock);

    b.SetInsertPoint(bodyBlock);
    emitLoopBody(body.get(), afterBlock, condBlock, ctx, [&] {
        if (!isChannel) {
            llvm::Value* elem = nullptr;
            if (key) {
                elem = loadValue(key, elemType, ctx);
            } else {
                b.CreateStore(b.CreateAdd(index, b.getInt64(1)), position);
                if (arrayPtr) {
                    llvm::Value* elemPtr = b.CreateGEP(arrayTy, arrayPtr, { b.getInt64(0), index }, "arr.for.elem");
                    elem = loadValue(elemPtr, elemType, ctx);
                } else if (isSpanType(iterableType)) {
                    llvm::Value* spPtr = b.CreateExtractValue(held, 0, "span.ptr");
                    llvm::Type* elemTy = typeInfoToLLVMValueType(elemType, ctx.context);
                    llvm::Value* elemPtr = b.CreateGEP(elemTy, spPtr, { index }, "span.for.elem");
                    elem = loadValue(elemPtr, elemType, ctx);
                } else {
                    elem = isStringType(iterableType)
                        ? b.CreateLoad(b.getInt8Ty(), b.CreateGEP(b.getInt8Ty(), stringData(held, ctx), index))
                        : loadValue(emitElementPointer(held, iterableType, index, ctx), elemType, ctx);
                }
            }
            b.CreateStore(borrowElem ? elem : takeOwned(elem, elemType, ctx), val);
        }
        if (!borrowElem) bindVariable(val, elemType, ctx);
        flushTemps(ctx);
    });

    b.SetInsertPoint(afterBlock);
    emitScopeCleanup(ctx);
    return nullptr;
}

// ===== unsafe 块语句 =====
UnsafeStmt::UnsafeStmt(std::unique_ptr<StmtList> body) : body(std::move(body)) {}

void UnsafeStmt::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Unsafe" << std::endl;
    if (body) body->print(indent + 2);
}

llvm::Value* UnsafeStmt::codeGen(CodeGenContext& ctx) const
{
    ctx.pushCleanupScope();
    if (body) body->codeGen(ctx);
    if (!ctx.builder.GetInsertBlock()->empty() && ctx.builder.GetInsertBlock()->back().isTerminator()) {
        ctx.cleanupStack.pop_back();
    } else {
        emitScopeCleanup(ctx);
    }
    return nullptr;
}

// ===== 内联汇编语句 =====
AsmStmt::AsmStmt(std::string asmTemplate, std::string constraints, std::vector<std::unique_ptr<Expr>> args)
    : asmTemplate(std::move(asmTemplate)), constraints(std::move(constraints)), args(std::move(args)) {}

void AsmStmt::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Asm(\"" << asmTemplate << "\", \"" << constraints << "\")" << std::endl;
}

llvm::Value* AsmStmt::codeGen(CodeGenContext& ctx) const
{
    auto& b = ctx.builder;
    std::vector<llvm::Value*> vals;
    std::vector<llvm::Type*> argTypes;
    for (const auto& a : args) {
        llvm::Value* v = a->codeGen(ctx);
        if (!v) return nullptr;
        vals.push_back(v);
        argTypes.push_back(v->getType());
    }
    auto* fnTy = llvm::FunctionType::get(b.getVoidTy(), argTypes, false);
    auto* ia = llvm::InlineAsm::get(fnTy, asmTemplate, constraints, /*hasSideEffects=*/true);
    b.CreateCall(fnTy, ia, vals);
    return nullptr;
}

// ===== match 语句节点 =====
MatchStmt::MatchStmt(std::unique_ptr<Expr> subject, std::vector<MatchArm> arms)
    : subject(std::move(subject)), arms(std::move(arms)) {}

void MatchStmt::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "MatchStmt" << std::endl;
    if (subject) subject->print(indent + 2);
}

llvm::Value* MatchStmt::codeGen(CodeGenContext& ctx) const
{
    auto& b = ctx.builder;
    llvm::Function* fn = b.GetInsertBlock()->getParent();
    ctx.pushCleanupScope();
    llvm::AllocaInst* subjSlot = holdValue(subject.get(), subjectType, ctx);
    if (!subjSlot) { emitScopeCleanup(ctx); return nullptr; }
    flushTemps(ctx);

    auto* afterBB = llvm::BasicBlock::Create(ctx.context, "match.after", fn);
    std::vector<llvm::BasicBlock*> armBBs;
    llvm::BasicBlock* defaultBB = afterBB;
    for (size_t i = 0; i < arms.size(); ++i) {
        auto* bb = llvm::BasicBlock::Create(ctx.context, arms[i].isDefault ? "match.default" : "match.arm", fn);
        armBBs.push_back(bb);
        if (arms[i].isDefault) defaultBB = bb;
    }

    if (isStringType(subjectType)) {
        llvm::Value* subjStr = b.CreateLoad(b.getPtrTy(), subjSlot, "match.str");
        for (size_t i = 0; i < arms.size(); ++i) {
            if (arms[i].isDefault) continue;
            for (const auto& pat : arms[i].patterns) {
                llvm::Value* pv = pat.expr->codeGen(ctx);
                if (!pv) continue;
                llvm::Value* eq = b.CreateCall(
                    runtimeFn(ctx, "vlang_string_eq", b.getInt32Ty(), { b.getPtrTy(), b.getPtrTy() }),
                    { subjStr, pv }, "match.streq");
                flushTemps(ctx);
                auto* nextBB = llvm::BasicBlock::Create(ctx.context, "match.next", fn);
                b.CreateCondBr(b.CreateIsNotNull(eq), armBBs[i], nextBB);
                b.SetInsertPoint(nextBB);
            }
        }
        b.CreateBr(defaultBB);
    } else if (isTaggedEnumType(subjectType)) {
        llvm::StructType* enumTy = getTaggedEnumStructType(subjectType.className, ctx.context);
        llvm::Value* tag = b.CreateLoad(b.getInt32Ty(), b.CreateStructGEP(enumTy, subjSlot, 0, "tag.ptr"), "match.tag");
        llvm::SwitchInst* sw = b.CreateSwitch(tag, defaultBB, static_cast<unsigned>(arms.size()));
        for (size_t i = 0; i < arms.size(); ++i) {
            if (arms[i].isDefault) continue;
            for (const auto& pat : arms[i].patterns) {
                if (pat.resolvedTag >= 0) {
                    sw->addCase(b.getInt32(static_cast<uint32_t>(pat.resolvedTag)), armBBs[i]);
                }
            }
        }
    } else {
        llvm::Value* val = b.CreateLoad(subjSlot->getAllocatedType(), subjSlot, "match.val");
        auto* intTy = llvm::cast<llvm::IntegerType>(val->getType());
        llvm::SwitchInst* sw = b.CreateSwitch(val, defaultBB, static_cast<unsigned>(arms.size()));
        for (size_t i = 0; i < arms.size(); ++i) {
            if (arms[i].isDefault) continue;
            for (const auto& pat : arms[i].patterns) {
                if (subjectType.kind == SymbolKind::Enum) {
                    sw->addCase(llvm::ConstantInt::get(intTy, static_cast<uint64_t>(pat.resolvedTag), !subjectType.isUnsigned), armBBs[i]);
                } else if (pat.expr) {
                    llvm::Value* pv = pat.expr->codeGen(ctx);
                    if (auto* ci = llvm::dyn_cast_or_null<llvm::ConstantInt>(pv)) {
                        sw->addCase(llvm::ConstantInt::get(intTy, ci->getZExtValue(), !subjectType.isUnsigned), armBBs[i]);
                    }
                }
            }
        }
    }

    for (size_t i = 0; i < arms.size(); ++i) {
        b.SetInsertPoint(armBBs[i]);
        ctx.pushCleanupScope();
        if (!arms[i].isDefault && isTaggedEnumType(subjectType) && arms[i].patterns.size() == 1
            && arms[i].patterns[0].isVariantBinding && arms[i].patterns[0].resolvedTag >= 0) {
            const auto& pat = arms[i].patterns[0];
            const auto& info = taggedEnumLayouts[subjectType.className];
            const auto& variant = info.variants[static_cast<size_t>(pat.resolvedTag)];
            llvm::StructType* enumTy = getTaggedEnumStructType(subjectType.className, ctx.context);
            llvm::Value* payloadPtr = b.CreateStructGEP(enumTy, subjSlot, 1, "payload.ptr");
            for (size_t f = 0; f < pat.bindings.size() && f < variant.fields.size(); ++f) {
                if (pat.bindings[f] == "_") continue;
                const TypeInfo& ftype = variant.fields[f].second;
                llvm::Value* fptr = b.CreateStructGEP(variant.payloadStructTy, payloadPtr, static_cast<unsigned>(f), pat.bindings[f] + ".src");
                llvm::Value* fval = takeOwned(loadValue(fptr, ftype, ctx), ftype, ctx);
                llvm::AllocaInst* bslot = createEntryAlloca(ctx, fval->getType(), pat.bindings[f]);
                b.CreateStore(fval, bslot);
                if (SymbolInfo* sym = arms[i].bodyScope ? arms[i].bodyScope->lookupLocal(pat.bindings[f]) : nullptr) {
                    sym->addr = bslot;
                }
                bindVariable(bslot, ftype, ctx);
            }
        }
        if (arms[i].body) arms[i].body->codeGen(ctx);
        if (!b.GetInsertBlock()->empty() && b.GetInsertBlock()->back().isTerminator()) {
            ctx.cleanupStack.pop_back();
        } else {
            emitScopeCleanup(ctx);
            b.CreateBr(afterBB);
        }
    }

    b.SetInsertPoint(afterBB);
    emitScopeCleanup(ctx);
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
    (void)ctx; // 语法分析已报错：delete 已移除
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
        channels[i] = holdValue(c.channel.get(), c.channelTypeInfo, ctx);
        if (!channels[i]) return nullptr;
        TypeInfo elem = containerElemType(c.channelTypeInfo);
        buffers[i] = createEntryAlloca(ctx, typeInfoToLLVMValueType(elem, ctx.context), "select.elem");
        if (c.kind == SelectCaseKind::Send) {
            llvm::Value* val = emitConvertedValue(*this, c.sendValue.get(), elem, ctx);
            if (!val) return nullptr;
            val = takeOwnedFrom(c.sendValue.get(), val, elem, ctx);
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
            // 不绑定变量时收到的值也在分支结束时释放
            if (!c.recvVarName.empty()) c.bodyScope->lookupLocal(c.recvVarName)->addr = buffers[i];
            bindVariable(buffers[i], elem, ctx);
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
