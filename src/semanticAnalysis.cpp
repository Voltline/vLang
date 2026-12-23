#include "semanticAnalysis.h"
#include "codegen_utils.h"
#include "errorReporter.h"
#include <algorithm>
#include <functional>
#include <map>
#include <utility>

namespace {

bool isPointerLike(const TypeInfo& type)
{
    return type.pointerLevel > 0 || type.kind == SymbolKind::Pointer;
}

bool isZeroLiteral(const Expr* expr)
{
    if (auto num = dynamic_cast<const NumberExpr*>(expr)) {
        return num->value == 0;
    }
    return false;
}

void warnZeroAsNil(const ASTNode& node, const TypeInfo& targetType, const Expr* expr)
{
    if (expr && isPointerLike(targetType) && isZeroLiteral(expr)) {
        reportWarningAt(node, "语义分析", "建议使用 nil 表示空指针，而非 0");
    }
}

} // namespace

/* SemanticAnalyzer 方法定义 */
// Public
void SemanticAnalyzer::analyze(Program& program)
{
    rootScope = std::make_unique<Scope>(nullptr);
    
    currentScope = rootScope.get();
    analyzeProgram(program);
    currentScope = nullptr;
}

// Private
void SemanticAnalyzer::analyzeProgram(Program& program)
{
    program.scope = currentScope;
    // 声明程序名为一个特殊符号
    SymbolInfo progInfo{ SymbolKind::Program, program.name->ident };
    declareSymbol(program.name->ident, progInfo);

    // ===== 注册内置函数 =====
    auto registerBuiltin = [&](const std::string& name, const std::string& llvmName,
                               const std::vector<TypeInfo>& params, TypeInfo retType) {
        SymbolInfo info(SymbolKind::Function, name);
        info.kind = SymbolKind::Function;
        info.llvmName = llvmName;
        info.paramTypes = params;
        info.returnType = retType;
        info.isBuiltin = true;
        declareSymbol(name, info);
    };

    TypeInfo voidType(SymbolKind::Invalid, {});
    voidType.isVoid = true;
    TypeInfo intType(SymbolKind::Int, {}); // GC 统计函数返回 i64，由代码生成截断
    TypeInfo floatType(SymbolKind::Float, {});

    // ===== import std: 标准库函数 =====
    bool hasImportStd = false;
    for (const auto& imp : program.imports) {
        if (imp == "std") {
            hasImportStd = true;
        } else if (imp != "net" && imp != "os") {
            reportError(program, "未知的模块：" + imp + "（可用：std、net、os）");
        }
    }

    if (hasImportStd) {
        registerBuiltin("std.clock_ms", "l25_clock_ms", {}, floatType);
        registerBuiltin("std.sleep_ms", "l25_sleep_ms", {intType}, voidType);
        registerBuiltin("std.exit",     "l25_exit",     {intType}, voidType);
        registerBuiltin("std.rand",     "l25_rand",     {},        intType);
        registerBuiltin("std.srand",    "l25_srand",    {intType}, voidType);
    }

    // ===== import net: 网络库函数 =====
    TypeInfo stringType(SymbolKind::String, {});
    bool hasImportNet = false;
    for (const auto& imp : program.imports) {
        if (imp == "net") hasImportNet = true;
    }
    if (hasImportNet) {
        registerBuiltin("net.tcp_listen",  "l25_net_tcp_listen",  {intType},               intType);
        registerBuiltin("net.tcp_accept",  "l25_net_tcp_accept",  {intType},               intType);
        registerBuiltin("net.tcp_connect", "l25_net_tcp_connect", {stringType, intType},    intType);
        registerBuiltin("net.tcp_send",    "l25_net_tcp_send",    {intType, stringType},    intType);
        registerBuiltin("net.tcp_recv",    "l25_net_tcp_recv",    {intType, intType},       stringType);
        registerBuiltin("net.close",       "l25_net_close",       {intType},               voidType);
        registerBuiltin("net.udp_socket",  "l25_net_udp_socket",  {},                      intType);
        registerBuiltin("net.udp_bind",    "l25_net_udp_bind",    {intType, intType},       intType);
        registerBuiltin("net.udp_sendto",  "l25_net_udp_sendto",  {intType, stringType, intType, stringType}, intType);
        registerBuiltin("net.udp_recvfrom","l25_net_udp_recvfrom",{intType, intType},       stringType);
    }

    // ===== import os: 系统与文件系统库函数 =====
    bool hasImportOs = false;
    for (const auto& imp : program.imports) {
        if (imp == "os") hasImportOs = true;
    }
    if (hasImportOs) {
        registerBuiltin("os.argc",        "l25_os_argc",        {},                       intType);
        registerBuiltin("os.argv",        "l25_os_argv",        {intType},                stringType);
        registerBuiltin("os.getenv",      "l25_os_getenv",      {stringType},             stringType);
        registerBuiltin("os.getpid",      "l25_os_getpid",      {},                       intType);
        registerBuiltin("os.getcwd",      "l25_os_getcwd",      {},                       stringType);
        registerBuiltin("os.chdir",       "l25_os_chdir",       {stringType},             intType);
        registerBuiltin("os.read_file",   "l25_os_read_file",   {stringType},             stringType);
        registerBuiltin("os.write_file",  "l25_os_write_file",  {stringType, stringType}, intType);
        registerBuiltin("os.append_file", "l25_os_append_file", {stringType, stringType}, intType);
        registerBuiltin("os.exists",      "l25_os_exists",      {stringType},             intType);
        registerBuiltin("os.is_dir",      "l25_os_is_dir",      {stringType},             intType);
        registerBuiltin("os.file_size",   "l25_os_file_size",   {stringType},             intType);
        registerBuiltin("os.mkdir",       "l25_os_mkdir",       {stringType},             intType);
        registerBuiltin("os.remove",      "l25_os_remove",      {stringType},             intType);
        registerBuiltin("os.rename",      "l25_os_rename",      {stringType, stringType}, intType);
        registerBuiltin("os.list_dir",    "l25_os_list_dir",    {stringType},             stringType);
        registerBuiltin("os.spawn",       "l25_os_spawn",       {stringType},             intType);
        registerBuiltin("os.read_stdin",  "l25_os_read_stdin",  {},                       stringType);
        registerBuiltin("os.stoi",        "l25_os_stoi",        {stringType},             intType);
        registerBuiltin("os.print",       "l25_os_print",       {stringType},             intType);
    }

    // ===== 注册 extern func C FFI 函数 =====
    for (auto& ext : program.externFuncs) {
        ext->scope = currentScope;
        const std::string& fnName = ext->name->ident;
        if (checkSameScopeSymbolExists(fnName)) {
            reportError(*ext, "外部函数 " + fnName + " 重定义");
            continue;
        }
        SymbolInfo info(SymbolKind::Function, fnName);
        info.llvmName = fnName;
        info.returnType = ext->returnType;
        info.isExtern = true;
        if (ext->params) {
            for (const auto& p : ext->params->params) {
                info.paramTypes.push_back(p->type);
            }
        }
        declareSymbol(fnName, info);
    }

    // GC 监测函数
    registerBuiltin("gc_stats",     "l25_gc_stats",     {}, voidType);
    registerBuiltin("gc_count",     "l25_gc_count",     {}, intType);
    registerBuiltin("gc_bytes",     "l25_gc_bytes",     {}, intType);
    registerBuiltin("gc_threshold", "l25_gc_threshold", {}, intType);
    registerBuiltin("gc_set_threshold", "l25_gc_set_threshold", {intType}, voidType);
    registerBuiltin("gc_total_allocs",     "l25_gc_total_allocs",     {}, intType);
    registerBuiltin("gc_total_collections","l25_gc_total_collections",{}, intType);
    registerBuiltin("gc_total_freed",      "l25_gc_total_freed",      {}, intType);
    registerBuiltin("gc_collect",   "l25_gc_collect",   {}, voidType);
    registerBuiltin("gc_pause",     "l25_gc_pause",     {}, voidType);
    registerBuiltin("gc_resume",    "l25_gc_resume",    {}, voidType);

    // ===== 注册枚举定义 =====
    for (auto& enumDecl : program.enums) {
        enumDecl->scope = currentScope;
        for (size_t i = 0; i < enumDecl->values.size(); i++) {
            const std::string& valName = enumDecl->values[i];
            if (checkSameScopeSymbolExists(valName)) {
                reportError(*enumDecl, "枚举值重定义：" + valName);
                continue;
            }
            SymbolInfo info(SymbolKind::Int, valName);
            info.isConst = true;
            info.constIntValue = static_cast<int>(i);
            declareSymbol(valName, info);
        }
    }

    // 先注册类符号
    for (auto& cls : program.classes) {
        const std::string& className = cls->name->ident;
        if (checkSameScopeSymbolExists(className)) {
            reportError(*cls, "类重定义：" + className);
            continue;
        }
        SymbolInfo classInfo{ SymbolKind::Class, className };
        for (const auto& field : cls->fields) {
            classInfo.classFields.emplace_back(field->name->ident, field->type);
        }
        classInfo.hasDestructor = static_cast<bool>(cls->dtor);
        for (const auto& method : cls->methods) {
            std::vector<TypeInfo> params;
            if (method->params) {
                for (const auto& param : method->params->params) {
                    params.push_back(param->type);
                }
            }
            classInfo.methodParamTypes[method->name->ident] = params;
            classInfo.methodReturnTypes[method->name->ident] = method->returnType;
        }
        declareSymbol(className, classInfo);
        classFieldLayouts[className] = classInfo.classFields;
        classMethodReturnTypes[className] = classInfo.methodReturnTypes;
        // 按定义顺序记录方法名（供反射使用）
        std::vector<std::string> methodNames;
        for (const auto& method : cls->methods) {
            methodNames.push_back(method->name->ident);
        }
        classMethodNames[className] = methodNames;
        classDecls[className] = cls.get();
    }

    checkClassLayouts(program);
    for (auto& cls : program.classes) {
        analyzeClass(*cls);
    }

    // 第一步：构建函数的符号表
    for (auto& func : program.functions) {
        const std::string& funcName = func->name->ident;

        if (checkSameScopeSymbolExists(funcName)) {
            reportError(*func, "函数 " + funcName + " 重定义");
            continue;
        }
        
        SymbolInfo funcInfo{ funcName, *func };
        declareSymbol(funcName, funcInfo);

        analyzeFunc(*func);
    }

    // 第二步：分析 main 函数体
    enterScope();
    analyzeStmts(program.main_body.get());
    exitScope();
    resolveIndirectCaptures();
}

// 按值内嵌的类字段不能形成环，否则对象大小无限
void SemanticAnalyzer::checkClassLayouts(Program& program)
{
    std::map<std::string, int> state; // 1 = 正在访问，2 = 已完成
    std::function<bool(const std::string&)> isFinite = [&](const std::string& name) {
        if (state[name]) return state[name] == 2;
        state[name] = 1;
        for (const auto& [fieldName, type] : classFieldLayouts[name]) {
            if (type.kind == SymbolKind::Class && type.pointerLevel == 0 && classDecls.count(type.className)
                && !isFinite(type.className)) return false;
        }
        state[name] = 2;
        return true;
    };
    for (auto& cls : program.classes) {
        if (!isFinite(cls->name->ident)) {
            reportError(*cls, "类 " + cls->name->ident + " 按值包含自身，请改用指针字段");
            return;
        }
    }
}

void SemanticAnalyzer::analyzeStmts(const StmtList* list)
{
    if (!list) return;
    for (const auto& stmt : list->stmts) analyzeStmt(*stmt);
}

void SemanticAnalyzer::declareVariable(const ASTNode& node, const std::string& name, const TypeInfo& type)
{
    if (checkSameScopeSymbolExists(name)) {
        reportError(node, "变量重定义：" + name);
        return;
    }
    declareSymbol(name, SymbolInfo{ name, type });
}

void SemanticAnalyzer::declareParams(const ParamList* params)
{
    if (!params) return;
    for (const auto& param : params->params) declareVariable(*param, param->ident, param->type);
}

void SemanticAnalyzer::analyzeFunc(Func& func)
{
    func.scope = currentScope;
    enterScope();
    func.body_scope = currentScope;
    captureFrames.push_back({ currentScope, &func.captures, true });
    const int outerLoopDepth = std::exchange(loopDepth, 0);
    const ReturnKind outerReturnKind = std::exchange(returnKind, ReturnKind::Value);
    declareParams(func.params.get());
    analyzeStmts(func.stmts.get());
    if (func.return_value) {
        analyzeExpr(*func.return_value);
        warnZeroAsNil(func, func.returnType, func.return_value.get());
    }
    returnKind = outerReturnKind;
    loopDepth = outerLoopDepth;
    captureFrames.pop_back();
    exitScope();
}

void SemanticAnalyzer::analyzeSpawn(SpawnStmt& spawn)
{
    enterScope();
    spawn.bodyScope = currentScope;
    captureFrames.push_back({ currentScope, &spawn.captures, false });
    const int outerLoopDepth = std::exchange(loopDepth, 0);
    const ReturnKind outerReturnKind = std::exchange(returnKind, ReturnKind::Plain);
    analyzeStmts(spawn.body.get());
    returnKind = outerReturnKind;
    loopDepth = outerLoopDepth;
    captureFrames.pop_back();
    exitScope();
}

void SemanticAnalyzer::analyzeClass(ClassDecl& cls)
{
    cls.scope = currentScope;
    currentClass = &cls;
    enterScope();
    classScope = currentScope;
    // 注册字段
    for (const auto& field : cls.fields) {
        if (checkSameScopeSymbolExists(field->name->ident)) {
            reportError(*field, "字段重定义：" + field->name->ident);
            continue;
        }
        declareSymbol(field->name->ident, SymbolInfo{ field->name->ident, field->type });
    }

    // 构造函数按参数数量重载
    std::vector<size_t> ctorArities;
    for (auto& ctor : cls.ctors) {
        size_t arity = ctor->params ? ctor->params->params.size() : 0;
        if (std::find(ctorArities.begin(), ctorArities.end(), arity) != ctorArities.end()) {
            reportError(*ctor, "参数数量相同的构造函数重定义：" + cls.name->ident);
            continue;
        }
        ctorArities.push_back(arity);
        analyzeMember(*ctor, ctor->bodyScope, ctor->params.get(), ctor->body.get(), nullptr, ReturnKind::Plain);
    }

    if (cls.dtor) {
        if (cls.dtor->name->ident != cls.name->ident) {
            reportError(*cls.dtor, "析构函数名称必须与类名一致");
        }
        analyzeMember(*cls.dtor, cls.dtor->bodyScope, nullptr, cls.dtor->body.get(), nullptr, ReturnKind::Plain);
    }

    // 方法
    std::vector<std::string> methodNames;
    for (auto& method : cls.methods) {
        const std::string& name = method->name->ident;
        if (std::find(methodNames.begin(), methodNames.end(), name) != methodNames.end()) {
            reportError(*method, "方法重定义：" + name);
            continue;
        }
        methodNames.push_back(name);
        analyzeMember(*method, method->bodyScope, method->params.get(), method->body.get(),
                      method->return_value.get(), ReturnKind::Value);
        warnZeroAsNil(*method, method->returnType, method->return_value.get());
    }
    exitScope();
    classScope = nullptr;
    currentClass = nullptr;
}

void SemanticAnalyzer::analyzeMember(ASTNode& member, Scope*& bodyScope, ParamList* params, StmtList* body,
                                     Expr* returnValue, ReturnKind kind)
{
    member.scope = currentScope;
    enterScope();
    bodyScope = currentScope;
    returnKind = kind;
    declareSymbol("this", SymbolInfo{ "this", TypeInfo{ SymbolKind::Class, {}, 1, false, currentClass->name->ident } });
    declareParams(params);
    analyzeStmts(body);
    if (returnValue) analyzeExpr(*returnValue);
    returnKind = ReturnKind::None;
    exitScope();
}

void SemanticAnalyzer::analyzeTarget(Expr& target, const std::string& message)
{
    analyzeExpr(target);
    if (!isLValue(&target)) {
        reportError(target, message);
        return;
    }
    if (auto* ident = dynamic_cast<IdentExpr*>(&target)) {
        if (!ident->symbol) return;
        if (ident->symbol->isConst) reportError(target, "不能修改常量：" + ident->ident);
        ident->symbol->isAssigned = true;
    }
}

TypeInfo SemanticAnalyzer::analyzeChannel(Expr& channel, const ASTNode& node, const std::string& message)
{
    analyzeExpr(channel);
    TypeInfo type = evaluateExprType(&channel);
    if (type.kind != SymbolKind::Channel) reportError(node, message);
    return type;
}

static TypeInfo channelElemType(const TypeInfo& channel)
{
    return channel.typeParams.empty() ? TypeInfo{ SymbolKind::Int, {} } : channel.typeParams[0];
}

void SemanticAnalyzer::analyzeStmt(Stmt& stmt)
{
    stmt.scope = currentScope;
    if (auto decl = dynamic_cast<DeclareStmt*>(&stmt)) {
        // 先分析初值再声明：初值中的同名变量指向外层
        TypeInfo& type = decl->name->type;
        if (decl->expr) {
            analyzeExpr(*decl->expr);
            if (type.isInferred) {
                TypeInfo inferred = evaluateExprType(decl->expr.get());
                if (inferred.isVoid && inferred.pointerLevel == 0) {
                    reportError(*decl, "不能用无返回值的调用初始化变量：" + decl->name->ident);
                } else if (inferred.kind != SymbolKind::Invalid) {
                    type = inferred;
                }
                type.isInferred = false;
            }
            warnZeroAsNil(*decl, type, decl->expr.get());
        }
        declareVariable(*decl, decl->name->ident, type);
    } else if (auto assign = dynamic_cast<AssignStmt*>(&stmt)) {
        analyzeTarget(*assign->name, "赋值目标必须是变量、元素或成员");
        analyzeExpr(*assign->expr);
        warnZeroAsNil(*assign, evaluateExprType(assign->name.get()), assign->expr.get());
    } else if (auto ifStmt = dynamic_cast<IfStmt*>(&stmt)) {
        analyzeBoolExpr(*ifStmt->condition);
        ifStmt->ifScope = enterScope();
        analyzeStmts(ifStmt->if_body.get());
        exitScope();
        if (ifStmt->else_body) {
            ifStmt->elseScope = enterScope();
            analyzeStmts(ifStmt->else_body.get());
            exitScope();
        }
    } else if (auto whileStmt = dynamic_cast<WhileStmt*>(&stmt)) {
        analyzeBoolExpr(*whileStmt->condition);
        whileStmt->loopBodyScope = enterScope();
        loopDepth++;
        analyzeStmts(whileStmt->loop_body.get());
        loopDepth--;
        exitScope();
    } else if (auto forStmt = dynamic_cast<ForStmt*>(&stmt)) {
        forStmt->loopBodyScope = enterScope();
        if (forStmt->init) analyzeStmt(*forStmt->init);
        analyzeBoolExpr(*forStmt->condition);
        if (forStmt->step) analyzeStmt(*forStmt->step);
        loopDepth++;
        analyzeStmts(forStmt->loop_body.get());
        loopDepth--;
        exitScope();
    } else if (auto funcCallStmt = dynamic_cast<FuncCallStmt*>(&stmt)) {
        analyzeCall(*funcCallStmt, funcCallStmt->name->ident, funcCallStmt->args.get());
    } else if (auto inputStmt = dynamic_cast<InputStmt*>(&stmt)) {
        for (auto& target : inputStmt->idents) analyzeTarget(*target, "不允许出现在输入列表的类型");
    } else if (auto outputStmt = dynamic_cast<OutputStmt*>(&stmt)) {
        for (const auto& expr : outputStmt->idents) analyzeExpr(*expr);
    } else if (auto printfStmt = dynamic_cast<PrintfStmt*>(&stmt)) {
        if (printfStmt->idents.empty()) {
            reportError(*printfStmt, "printf 至少需要一个格式字符串参数");
            return;
        }
        for (const auto& expr : printfStmt->idents) analyzeExpr(*expr);
    } else if (auto scanfStmt = dynamic_cast<ScanfStmt*>(&stmt)) {
        if (scanfStmt->idents.empty()) {
            reportError(*scanfStmt, "scanf 至少需要一个格式字符串参数");
            return;
        }
        analyzeExpr(*scanfStmt->idents[0]); // 格式串
        for (size_t i = 1; i < scanfStmt->idents.size(); i++) {
            analyzeTarget(*scanfStmt->idents[i], "scanf 参数必须是变量或数组元素");
        }
    } else if (auto funcDefStmt = dynamic_cast<Func*>(&stmt)) {
        const std::string& funcName = funcDefStmt->name->ident;
        if (checkSameScopeSymbolExists(funcName)) {
            reportError(*funcDefStmt, "函数 " + funcName + " 重定义");
            return;
        }
        declareSymbol(funcName, SymbolInfo{ funcName, *funcDefStmt });
        analyzeFunc(*funcDefStmt);
    } else if (auto exprStmt = dynamic_cast<ExprStmt*>(&stmt)) {
        if (exprStmt->expr) analyzeExpr(*exprStmt->expr);
    } else if (auto deleteStmt = dynamic_cast<DeleteStmt*>(&stmt)) {
        analyzeExpr(*deleteStmt->target);
    } else if (auto spawnStmt = dynamic_cast<SpawnStmt*>(&stmt)) {
        analyzeSpawn(*spawnStmt);
    } else if (dynamic_cast<BreakStmt*>(&stmt)) {
        if (loopDepth <= 0) reportError(stmt, "break 语句只能在循环内使用");
    } else if (dynamic_cast<ContinueStmt*>(&stmt)) {
        if (loopDepth <= 0) reportError(stmt, "continue 语句只能在循环内使用");
    } else if (auto retStmt = dynamic_cast<ReturnStmt*>(&stmt)) {
        if (returnKind == ReturnKind::None) {
            reportError(stmt, "return 语句只能在函数内使用");
        } else if (retStmt->value && returnKind == ReturnKind::Plain) {
            reportError(stmt, "构造函数、析构函数与 spawn 块不能返回值");
        }
        if (retStmt->value) analyzeExpr(*retStmt->value);
    } else if (auto chanRecv = dynamic_cast<ChannelRecvStmt*>(&stmt)) {
        // let val, ok = ch.recv();
        chanRecv->channelTypeInfo = analyzeChannel(*chanRecv->channel, *chanRecv, "recv 双返回值需要 channel 类型");
        declareVariable(*chanRecv, chanRecv->valName, channelElemType(chanRecv->channelTypeInfo));
        declareVariable(*chanRecv, chanRecv->okName, TypeInfo{ SymbolKind::Int, {} });
    } else if (auto forRange = dynamic_cast<ForRangeChannelStmt*>(&stmt)) {
        // for val in ch { ... }
        forRange->channelTypeInfo = analyzeChannel(*forRange->channel, *forRange, "for-in 需要 channel 类型");
        forRange->loopBodyScope = enterScope();
        declareVariable(*forRange, forRange->valName, channelElemType(forRange->channelTypeInfo));
        loopDepth++;
        analyzeStmts(forRange->body.get());
        loopDepth--;
        exitScope();
    } else if (auto selectStmt = dynamic_cast<SelectStmt*>(&stmt)) {
        analyzeSelect(*selectStmt);
    }
}

// select { case val = ch.recv(): { ... } case ch.send(x): { ... } default: { ... } }
void SemanticAnalyzer::analyzeSelect(SelectStmt& select)
{
    bool hasDefault = false;
    for (auto& c : select.cases) {
        if (c->kind == SelectCaseKind::Default) {
            if (hasDefault) reportError(select, "select 语句只能有一个 default 分支");
            hasDefault = true;
        } else {
            c->channelTypeInfo = analyzeChannel(*c->channel, select, "select case 需要 channel 类型");
            if (c->kind == SelectCaseKind::Send) analyzeExpr(*c->sendValue);
        }
        c->bodyScope = enterScope();
        if (c->kind == SelectCaseKind::Recv) {
            declareVariable(select, c->recvVarName, channelElemType(c->channelTypeInfo));
        }
        analyzeStmts(c->body.get());
        exitScope();
    }
}

void SemanticAnalyzer::addCapture(const std::vector<CaptureFrame>& frames, SymbolInfo* symbol, Scope* declScope)
{
    // 由内向外，直到声明该变量的代码块为止；中间各层都需要转交
    for (auto frame = frames.rbegin(); frame != frames.rend(); ++frame) {
        for (Scope* walk = declScope; walk; walk = walk->getParent()) {
            if (walk == frame->scope) return;
        }
        auto& captures = *frame->captures;
        if (std::find(captures.begin(), captures.end(), symbol) == captures.end()) captures.push_back(symbol);
        if (frame->byReference) symbol->escapes = true;
        capturedFrom[symbol] = declScope;
    }
}

// 调用带捕获的函数时，调用方所在的各层代码块也要捕获相同变量。
// 递归与兄弟函数的捕获列表在分析调用时可能尚不完整，因此统一迭代到不再变化
void SemanticAnalyzer::resolveIndirectCaptures()
{
    auto countCaptures = [&] {
        size_t total = 0;
        for (const auto& site : callSites) {
            for (const auto& frame : site.frames) total += frame.captures->size();
        }
        return total;
    };
    for (size_t before = 0, after = countCaptures(); before != after;) {
        before = after;
        for (const auto& site : callSites) {
            const std::vector<SymbolInfo*> captures = site.callee->captures;
            for (auto* symbol : captures) addCapture(site.frames, symbol, capturedFrom[symbol]);
        }
        after = countCaptures();
    }
}

void SemanticAnalyzer::analyzeIdent(IdentExpr& ident)
{
    ident.symbol = currentScope->lookup(ident.ident);
    if (!ident.symbol) {
        reportError(ident, ident.ident.empty() ? "变量名为空" : "变量未声明：" + ident.ident);
        return;
    }
    Scope* declScope = findSymbolScope(ident.ident);
    if (classScope && declScope == classScope) {
        reportError(ident, "访问类字段需要写作 this." + ident.ident);
        return;
    }
    const SymbolKind kind = ident.symbol->kind;
    if (kind != SymbolKind::Function && kind != SymbolKind::Program && !ident.symbol->isConst) {
        addCapture(captureFrames, ident.symbol, declScope);
    }
}

void SemanticAnalyzer::analyzeArgs(const ASTNode& node, const ArgList* args, const std::vector<TypeInfo>* paramTypes)
{
    if (!args) return;
    for (size_t i = 0; i < args->args.size(); ++i) {
        analyzeExpr(*args->args[i]);
        if (paramTypes && i < paramTypes->size()) warnZeroAsNil(node, (*paramTypes)[i], args->args[i].get());
    }
}

void SemanticAnalyzer::analyzeCall(const ASTNode& node, const std::string& name, const ArgList* args)
{
    SymbolInfo* function = currentScope->lookup(name);
    analyzeArgs(node, args, function ? &function->paramTypes : nullptr);
    if (!function) {
        reportError(node, "函数未声明：" + name);
        return;
    }
    if (function->kind != SymbolKind::Function) {
        reportError(node, "不是函数，无法调用：" + name);
        return;
    }
    size_t argCount = args ? args->args.size() : 0;
    if (argCount != function->paramTypes.size()) {
        reportError(node, "函数调用参数数量不匹配：" + name + " 调用需要" + std::to_string(function->paramTypes.size())
                          + "个参数，但调用时传入" + std::to_string(argCount) + "个参数");
    }
    if (function->funcDef) callSites.push_back({ captureFrames, function->funcDef });
}

// 内置类型的方法与参数数量
static const std::map<std::string, size_t>* builtinMethods(SymbolKind kind, std::string& typeName)
{
    using Methods = std::map<std::string, size_t>;
    static const Methods vectorMethods{ {"push", 1}, {"pop", 0}, {"get", 1}, {"set", 2}, {"len", 0} };
    static const Methods mapMethods{ {"set", 2}, {"get", 1}, {"contains", 1}, {"erase", 1}, {"len", 0} };
    static const Methods dequeMethods{ {"push_front", 1}, {"push_back", 1}, {"pop_front", 0}, {"pop_back", 0},
                                       {"get", 1}, {"set", 2}, {"front", 0}, {"back", 0}, {"len", 0} };
    static const Methods queueMethods{ {"push", 1}, {"pop", 0}, {"front", 0}, {"back", 0}, {"len", 0} };
    static const Methods channelMethods{ {"send", 1}, {"recv", 0}, {"len", 0}, {"close", 0}, {"closed", 0} };
    static const Methods stringMethods{ {"substr", 2}, {"find", 1}, {"char_at", 1}, {"to_upper", 0}, {"to_lower", 0},
                                        {"replace", 2}, {"contains", 1} };
    switch (kind) {
    case SymbolKind::Vector:  typeName = "vector";  return &vectorMethods;
    case SymbolKind::Map:     typeName = "map";     return &mapMethods;
    case SymbolKind::Deque:   typeName = "deque";   return &dequeMethods;
    case SymbolKind::Queue:   typeName = "queue";   return &queueMethods;
    case SymbolKind::Channel: typeName = "channel"; return &channelMethods;
    case SymbolKind::String:  typeName = "string";  return &stringMethods;
    default: return nullptr;
    }
}

void SemanticAnalyzer::analyzeMethodCall(const MethodCallExpr& call)
{
    const std::string& name = call.method->ident;
    // 命名空间限定的函数调用（如 std.rand()）
    if (auto* ident = dynamic_cast<IdentExpr*>(call.target.get())) {
        const std::string qualifiedName = ident->ident + "." + name;
        SymbolInfo* function = currentScope->lookup(qualifiedName);
        if (function && function->kind == SymbolKind::Function) {
            analyzeCall(call, qualifiedName, call.args.get());
            return;
        }
    }

    analyzeExpr(*call.target);
    TypeInfo targetType = evaluateExprType(call.target.get());
    size_t argCount = call.args ? call.args->args.size() : 0;

    std::string typeName;
    if (const auto* methods = targetType.pointerLevel == 0 ? builtinMethods(targetType.kind, typeName) : nullptr) {
        analyzeArgs(call, call.args.get(), nullptr);
        auto it = methods->find(name);
        if (it == methods->end() || it->second != argCount) {
            reportError(call, typeName + " 不存在方法或参数数量不匹配：" + name);
        }
        return;
    }

    SymbolInfo* cls = targetType.className.empty() ? nullptr : rootScope->lookup(targetType.className);
    auto method = cls ? cls->methodParamTypes.find(name) : decltype(cls->methodParamTypes.find(name)){};
    const bool isObject = targetType.kind == SymbolKind::Class && targetType.pointerLevel <= 1;
    const bool found = isObject && cls && cls->kind == SymbolKind::Class && method != cls->methodParamTypes.end();
    analyzeArgs(call, call.args.get(), found ? &method->second : nullptr);
    if (!isObject || targetType.className.empty()) {
        reportError(call, "方法调用目标不是类类型");
    } else if (!cls || cls->kind != SymbolKind::Class) {
        reportError(call, "未知的类：" + targetType.className);
    } else if (!found) {
        reportError(call, "方法不存在：" + name);
    } else if (argCount != method->second.size()) {
        reportError(call, "方法参数数量不匹配");
    }
}

void SemanticAnalyzer::analyzeExpr(Expr& expr)
{
    expr.scope = currentScope;
    if (auto ident = dynamic_cast<IdentExpr*>(&expr)) {
        analyzeIdent(*ident);
    } else if (auto binary = dynamic_cast<const BinaryExpr*>(&expr)) {
        analyzeExpr(*binary->lhs);
        analyzeExpr(*binary->rhs);
    } else if (auto unary = dynamic_cast<const UnaryExpr*>(&expr)) {
        analyzeExpr(*unary->rhs);
    } else if (auto funcCallExpr = dynamic_cast<const FuncCallExpr*>(&expr)) {
        analyzeCall(*funcCallExpr, funcCallExpr->name->ident, funcCallExpr->args.get());
    } else if (auto subscript = dynamic_cast<const ArraySubscriptExpr*>(&expr)) {
        if (!subscript->array) {
            reportError(expr, "数组访问表达式非法，缺失数组对象");
            return;
        }
        analyzeExpr(*subscript->array);
        for (const auto& index : subscript->subscript) analyzeExpr(*index);
        const SymbolInfo* array = subscript->array->symbol;
        if (!array) return;
        const bool isContainer = array->pointerLevel == 0
            && (array->kind == SymbolKind::Vector || array->kind == SymbolKind::Map || array->kind == SymbolKind::Deque);
        const bool isPointer = array->kind == SymbolKind::Pointer && array->pointerLevel > 0;
        if (array->kind == SymbolKind::Array) {
            if (array->dimensions.size() != subscript->subscript.size()) {
                reportError(*subscript, "下标访问与数组维度不匹配：" + subscript->array->ident);
            }
        } else if (!isContainer && !isPointer) {
            reportError(*subscript, "尝试访问非数组/非容器变量的下标：" + array->name);
        } else if (subscript->subscript.size() != 1) {
            reportError(*subscript, "容器或指针的下标访问只允许一个索引");
        }
    } else if (auto addrExpr = dynamic_cast<const AddressOfExpr*>(&expr)) {
        analyzeExpr(*addrExpr->target);
        if (auto* target = dynamic_cast<IdentExpr*>(addrExpr->target.get()); target && target->symbol) {
            target->symbol->escapes = true;
        }
    } else if (auto derefExpr = dynamic_cast<const DereferenceExpr*>(&expr)) {
        analyzeExpr(*derefExpr->pointerExpr);
    } else if (auto member = dynamic_cast<const MemberAccessExpr*>(&expr)) {
        analyzeExpr(*member->target);
        TypeInfo targetType = evaluateExprType(member->target.get());
        if (targetType.kind != SymbolKind::Class || targetType.className.empty() || targetType.pointerLevel > 1) {
            reportError(*member, "成员访问目标不是类类型");
            return;
        }
        SymbolInfo* cls = rootScope->lookup(targetType.className);
        if (!cls || cls->kind != SymbolKind::Class) {
            reportError(*member, "未知的类：" + targetType.className);
            return;
        }
        const std::string& name = member->member->ident;
        if (std::none_of(cls->classFields.begin(), cls->classFields.end(), [&](const auto& f) { return f.first == name; })) {
            reportError(*member, "类中不存在成员：" + name);
        }
    } else if (auto methodCall = dynamic_cast<const MethodCallExpr*>(&expr)) {
        analyzeMethodCall(*methodCall);
    } else if (auto newExpr = dynamic_cast<const NewExpr*>(&expr)) {
        const std::string& className = newExpr->className->ident;
        size_t argCount = newExpr->args ? newExpr->args->args.size() : 0;
        const std::vector<TypeInfo>* paramTypes = nullptr;
        std::vector<TypeInfo> ctorTypes;
        auto cls = classDecls.find(className);
        if (cls != classDecls.end()) {
            for (const auto& ctor : cls->second->ctors) {
                if ((ctor->params ? ctor->params->params.size() : 0) != argCount) continue;
                if (ctor->params) {
                    for (const auto& param : ctor->params->params) ctorTypes.push_back(param->type);
                }
                paramTypes = &ctorTypes;
            }
        }
        analyzeArgs(*newExpr, newExpr->args.get(), paramTypes);
        if (cls == classDecls.end()) {
            reportError(*newExpr, "未知的类：" + className);
        } else if (argCount > 0 && !paramTypes) {
            reportError(*newExpr, "未找到匹配参数数量的构造函数");
        }
    } else if (auto newArrExpr = dynamic_cast<const NewArrayExpr*>(&expr)) {
        if (newArrExpr->sizeExpr) analyzeExpr(*newArrExpr->sizeExpr);
        else reportError(*newArrExpr, "new 数组缺少大小表达式");
    } else if (auto strlenExpr = dynamic_cast<const StrlenExpr*>(&expr)) {
        analyzeExpr(*strlenExpr->target);
    } else if (auto itosExpr = dynamic_cast<const ItosExpr*>(&expr)) {
        analyzeExpr(*itosExpr->value);
    } else if (auto tnExpr = dynamic_cast<const TypenameExpr*>(&expr)) {
        analyzeExpr(*tnExpr->target);
    } else if (auto fcExpr = dynamic_cast<const FieldCountExpr*>(&expr)) {
        analyzeExpr(*fcExpr->target);
    } else if (auto mcExpr = dynamic_cast<const MethodCountExpr*>(&expr)) {
        analyzeExpr(*mcExpr->target);
    } else if (auto fnExpr = dynamic_cast<const FieldNameExpr*>(&expr)) {
        analyzeExpr(*fnExpr->target);
        analyzeExpr(*fnExpr->index);
    } else if (auto mnExpr = dynamic_cast<const MethodNameExpr*>(&expr)) {
        analyzeExpr(*mnExpr->target);
        analyzeExpr(*mnExpr->index);
    } else if (auto invokeExpr = dynamic_cast<const InvokeExpr*>(&expr)) {
        analyzeExpr(*invokeExpr->target);
        analyzeExpr(*invokeExpr->methodName);
        analyzeArgs(*invokeExpr, invokeExpr->args.get(), nullptr);
    }
}

void SemanticAnalyzer::declareSymbol(const std::string& name, const SymbolInfo& info)
{
    if (!currentScope) {
        std::cerr << "错误: 作用域未初始化，无法声明符号" << name << std::endl;
        return;
    }
    currentScope->declare(name, info);
}

bool SemanticAnalyzer::checkSameScopeSymbolExists(const std::string& name)
{
    return currentScope->lookupLocal(name) != nullptr;
}

Scope* SemanticAnalyzer::enterScope()
{
    currentScope = currentScope->createChild();
    return currentScope;
}

void SemanticAnalyzer::exitScope()
{
    if (!currentScope) {
        std::cerr << "错误: 已位于全局作用域, 无法退出" << std::endl;
        return;
    }
    currentScope = currentScope->getParent();
}

Scope* SemanticAnalyzer::findSymbolScope(const std::string& name)
{
    Scope* scopeIter = currentScope;
    while (scopeIter) {
        if (scopeIter->lookupLocal(name)) {
            return scopeIter;
        }
        scopeIter = scopeIter->getParent();
    }
    return nullptr;
}

void SemanticAnalyzer::analyzeBoolExpr(BoolExpr& boolExpr)
{
    boolExpr.scope = currentScope;
    if (boolExpr.symbol == "&&" || boolExpr.symbol == "||") {
        // 逻辑二元运算：递归分析两个子布尔表达式
        if (boolExpr.bool_lhs) analyzeBoolExpr(*boolExpr.bool_lhs);
        if (boolExpr.bool_rhs) analyzeBoolExpr(*boolExpr.bool_rhs);
    } else if (boolExpr.symbol == "!") {
        // 逻辑非：递归分析操作数
        if (boolExpr.bool_lhs) analyzeBoolExpr(*boolExpr.bool_lhs);
    } else {
        // 比较运算：分析左右表达式
        if (boolExpr.lhs) analyzeExpr(*boolExpr.lhs);
        if (boolExpr.rhs) analyzeExpr(*boolExpr.rhs);
    }
}

void SemanticAnalyzer::reportError(const ASTNode& node, const std::string& msg)
{
    reportErrorAt(node, "语义分析", msg);
}