#include "semanticAnalysis.h"
#include "comptime.h"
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

bool containsSpan(const TypeInfo& type)
{
    if (type.kind == SymbolKind::Span) return true;
    for (const auto& p : type.typeParams) {
        if (containsSpan(p)) return true;
    }
    return false;
}

bool isStrictAncestorScope(const Scope* ancestor, const Scope* descendant)
{
    if (!ancestor || !descendant || ancestor == descendant) return false;
    for (const Scope* walk = descendant->getParent(); walk; walk = walk->getParent()) {
        if (walk == ancestor) return true;
    }
    return false;
}

// 若 expr 是直接从局部定长数组派生的 span（或另一个指向局部数组的 span 变量），返回该局部数组的声明作用域
Scope* findLocalSpanOrigin(const Expr* expr, const std::function<Scope*(const std::string&)>& lookupScope)
{
    if (!expr) return nullptr;
    if (auto* id = dynamic_cast<const IdentExpr*>(expr)) {
        return id->symbol ? id->symbol->spanOriginScope : nullptr;
    }
    if (auto* ref = dynamic_cast<const ExprRef*>(expr)) return findLocalSpanOrigin(ref->target, lookupScope);
    // 对另一个 span 取子视图、或者调用返回 span 的函数：结果可能指向任何一个作为实参的 span 所指的内存
    auto fromSpanArgs = [&](const ArgList* args) -> Scope* {
        if (!args) return nullptr;
        for (const auto& arg : args->args) {
            if (!isSpanType(evaluateExprType(arg.get()))) continue;
            if (Scope* s = findLocalSpanOrigin(arg.get(), lookupScope)) return s;
        }
        return nullptr;
    };
    if (auto* mc = dynamic_cast<const MethodCallExpr*>(expr)) {
        TypeInfo targetTy = evaluateExprType(mc->target.get());
        if (mc->method->ident == "span" && targetTy.kind == SymbolKind::Array && targetTy.pointerLevel == 0) {
            // 沿着值类型的路径（struct 字段、定长数组元素）找到根变量；途中经过对象引用或容器时内存在堆上
            const Expr* walk = mc->target.get();
            while (true) {
                if (auto* r = dynamic_cast<const ExprRef*>(walk)) { walk = r->target; continue; }
                if (auto* member = dynamic_cast<const MemberAccessExpr*>(walk)) {
                    const TypeInfo base = evaluateExprType(member->target.get());
                    if (base.pointerLevel != 0 || !structTypeNames.count(base.className)) {
                        // struct 方法里的 this 指向接收者，它可能是调用方的局部变量
                        auto* self = dynamic_cast<const IdentExpr*>(member->target.get());
                        if (self && self->ident == "this" && structTypeNames.count(base.className)) return lookupScope("this");
                        return nullptr;
                    }
                    walk = member->target.get();
                    continue;
                }
                if (auto* sub = dynamic_cast<const ArraySubscriptExpr*>(walk)) {
                    const TypeInfo base = evaluateExprType(sub->array.get());
                    if (base.kind != SymbolKind::Array || base.pointerLevel != 0) return nullptr;
                    walk = sub->array.get();
                    continue;
                }
                break;
            }
            if (auto* id = dynamic_cast<const IdentExpr*>(walk)) return lookupScope(id->ident);
            return nullptr;
        }
        if (isSpanType(targetTy)) return findLocalSpanOrigin(mc->target.get(), lookupScope);
        if (isRawPtrType(targetTy)) return nullptr; // as_span：unsafe，由程序员保证
        if (isSpanType(evaluateExprType(expr))) return fromSpanArgs(mc->args.get());
    }
    if (auto* fc = dynamic_cast<const FuncCallExpr*>(expr); fc && isSpanType(evaluateExprType(expr))) {
        return fromSpanArgs(fc->args.get());
    }
    return nullptr;
}

// expr 将用作 targetType 类型的值：确定列表字面量的元素类型，并检查空指针的写法
void expectType(const ASTNode& node, const TypeInfo& targetType, Expr* expr)
{
    if (expr && !isTupleType(targetType) && targetType.kind != SymbolKind::Invalid && !dynamic_cast<TupleExpr*>(expr)) {
        if (const TypeInfo srcType = evaluateExprType(expr); isTupleType(srcType)) {
            reportErrorAt(*expr, "语义分析", "这个调用返回 " + std::to_string(srcType.typeParams.size()) + " 个值 "
                                            + describeType(srcType) + "，此处需要单个 " + describeType(targetType)
                                            + "；请先解构，例如 let a, b = ...（不需要的位置用 _）");
            return;
        }
    }
    if (auto* list = dynamic_cast<ListExpr*>(expr)) {
        if (targetType.kind == SymbolKind::Array && targetType.pointerLevel == 0) {
            if (targetType.dims.size() != 1 || list->elements.size() != static_cast<size_t>(targetType.dims[0])) {
                reportErrorAt(node, "语义分析", "数组字面量长度不匹配：需要 " + std::to_string(targetType.dims.empty() ? 0 : targetType.dims[0])
                                               + " 个元素，实际为 " + std::to_string(list->elements.size()) + " 个");
                return;
            }
            list->type = targetType;
            const TypeInfo elem = arrayElemType(targetType);
            for (const auto& element : list->elements) expectType(node, elem, element.get());
            return;
        }
        if (targetType.kind != SymbolKind::Vector || targetType.pointerLevel > 0) return;
        list->type = targetType;
        for (const auto& element : list->elements) expectType(node, containerElemType(targetType), element.get());
        return;
    }
    if (expr && isPointerLike(targetType) && isZeroLiteral(expr)) {
        reportWarningAt(node, "语义分析", "建议使用 nil 表示空指针，而非 0");
    }
    if (expr && isInterfaceType(targetType)) {
        TypeInfo srcType = evaluateExprType(expr);
        if (srcType.kind == SymbolKind::Class && srcType.pointerLevel == 0 && !srcType.className.empty()
            && implementsInterface(srcType.className, targetType.className)) {
            reportErrorAt(node, "语义分析", "struct " + describeType(srcType) + " 是值类型，不能当作接口值 "
                                           + describeType(targetType) + " 使用；需要接受多种实现时可以写泛型约束 <T: "
                                           + describeType(targetType) + ">");
        }
    }
    if (expr && isSpanType(targetType)) {
        TypeInfo srcType = evaluateExprType(expr);
        if (isSpanType(srcType) && spanElemType(srcType).isReadonly && !spanElemType(targetType).isReadonly) {
            reportErrorAt(node, "语义分析", "不能将只读视图 " + describeType(srcType) + " 转为可写视图 " + describeType(targetType));
        }
    }
    // Two instances of one generic class with other type arguments (State<float> for State<f64>):
    // found here, with the usual cause, rather than when the code is generated
    if (expr && targetType.kind == SymbolKind::Class && targetType.pointerLevel > 0 && !isFuncValueType(targetType)
        && !isTupleType(targetType)) {
        const std::string& want = targetType.className;
        const size_t lt = want.find('<');
        TypeInfo srcType = evaluateExprType(expr);
        const std::string& got = srcType.className;
        if (lt != std::string::npos && srcType.kind == SymbolKind::Class && srcType.pointerLevel == targetType.pointerLevel
            && got != want && got.compare(0, lt + 1, want, 0, lt + 1) == 0 && !isFuncValueType(srcType)) {
            std::string hint;
            std::string widened = got;
            for (size_t at = 0; (at = widened.find("float", at)) != std::string::npos; at += 3) widened.replace(at, 5, "f64");
            if (widened == want) hint = "（浮点字面量默认是 float，需要 f64 时写 f64(...)）";
            reportErrorAt(node, "语义分析", "类型不匹配：需要 " + describeType(targetType) + "，实际为 "
                                           + describeType(srcType) + hint);
        }
    }
    if (expr && targetType.kind == SymbolKind::Enum) {
        TypeInfo srcType = evaluateExprType(expr);
        if (srcType.kind == SymbolKind::Int) {
            reportErrorAt(node, "语义分析", "类型不匹配：需要 " + describeType(targetType) + "，实际为 "
                                           + describeType(srcType) + "（整数转枚举请显式写作 " + targetType.className + "(...)）");
        } else if (srcType.kind == SymbolKind::Enum && srcType.className != targetType.className) {
            reportErrorAt(node, "语义分析", "类型不匹配：需要 " + describeType(targetType) + "，实际为 " + describeType(srcType));
        }
    }
}

std::vector<TypeInfo> paramTypesOf(const ParamList* params)
{
    std::vector<TypeInfo> types;
    if (params) {
        for (const auto& param : params->params) types.push_back(param->type);
    }
    return types;
}

// 返回类型的末位是否为 error
bool endsWithError(const TypeInfo& type)
{
    return isErrorType(type) || (isTupleType(type) && isErrorType(type.typeParams.back()));
}

bool isBuiltinModule(const std::string& path)
{
    return path == "std" || path == "net" || path == "cpu" || path == "arch.neon" || path == "arch.rvv";
}

// 已删除的旧写法与对应的新写法；没有时返回空串
std::string replacementHint(const std::string& name)
{
    static const std::map<std::string, std::string> hints{
        { "output", "println(...)" }, { "puts", "println(...)" }, { "printf", "print(f\"...\")" },
        { "input", "readln()，再用 parse_int(s) 转换" }, { "scanf", "readln()，再用 parse_int(s) 转换" },
        { "itos", "f\"{n}\"" }, { "strlen", "s.len()" }, { "null", "nil" }, { "long", "i64" }, { "char", "byte" },
        { "os.print", "print(...)" }, { "os.stoi", "parse_int(s)" },
        { "std.exit", "os.exit(code)" }, { "os.argc", "os.args().len()" }, { "os.argv", "os.args()[i]" },
        { "os.getenv", "os.env(name)" }, { "os.getpid", "os.pid()" }, { "os.getcwd", "os.cwd()" },
        { "os.file_size", "os.stat(path) 的 size" }, { "os.spawn", "os.run([...])" },
        { "os.read_stdin", "os.stdin().read_all()" },
        { "gc_collect", "collect_cycles()" }, { "gc_count", "live_objects()" }, { "gc_stats", "memory_stats()" },
        { "gc_bytes", "live_bytes()" }, { "gc_threshold", "cycle_threshold()" },
        { "gc_set_threshold", "set_cycle_threshold(n)" }, { "gc_pause", "pause_cycles()" },
        { "gc_resume", "resume_cycles()" }, { "gc_total_allocs", "total_allocs()" },
        { "gc_total_collections", "total_collections()" }, { "gc_total_freed", "total_freed()" },
    };
    auto it = hints.find(name);
    return it == hints.end() ? "" : "（已删除，请使用 " + it->second + "）";
}

// 由编译器处理、不能重新定义的函数名
bool isReservedFunction(const std::string& name)
{
    static const std::set<std::string> names{ "print", "println", "eprint", "eprintln", "readln", "parse_int" };
    return names.count(name);
}

std::string lastSegment(const std::string& path)
{
    const size_t dot = path.rfind('.');
    return dot == std::string::npos ? path : path.substr(dot + 1);
}

} // namespace

/* SemanticAnalyzer 方法定义 */
// Public
void SemanticAnalyzer::analyze(Program& program)
{
    rootScope = std::make_unique<Scope>(nullptr);
    currentScope = rootScope.get();
    registerBuiltins();

    // 被导入的模块排在导入它的模块之前（循环导入时保持发现顺序）：一个模块的代码体分析时，
    // 它用到的其他模块的常量类型已经推导好，与主文件是否也导入了它们无关
    std::vector<Program*> modules;
    std::set<Program*> placed;
    std::set<Program*> visiting;
    std::function<void(Program*)> place = [&](Program* module) {
        if (placed.count(module) || visiting.count(module)) return;
        visiting.insert(module);
        for (auto& import : module->imports) {
            if (import.module) place(import.module);
        }
        visiting.erase(module);
        placed.insert(module);
        modules.push_back(module);
    };
    for (auto& module : program.modules) place(module.get());
    place(&program);

    // 先完成全部声明，再分析代码体：函数与类可以先使用后定义，也可以跨文件互相引用
    for (auto* module : modules) declareModule(*module);
    for (auto* module : modules) linkImports(*module);
    registerClasses(modules);
    for (auto* module : modules) resolveSignatures(*module);
    for (auto* module : modules) analyzeModule(*module);
    analyzeInstances();
    // 执行器会被 spawn、job 和别的线程一起用：实现 Executor 的类必须可以共享
    for (const auto& [cls, ifaces] : classInterfaces) {
        if (std::find(ifaces.begin(), ifaces.end(), "Executor") == ifaces.end()) continue;
        std::string why;
        if (!isShareableClass(cls, why) && classDecls.count(cls)) {
            reportError(*classDecls[cls], "实现 Executor 的类 " + cls + " 必须可以在线程间共享：" + why);
        }
    }
    resolveIndirectCaptures();
    markLastUses();
    for (const auto& use : functionUses) {
        if (!use.function->captures.empty()) {
            reportError(*use.node, "嵌套函数 " + use.function->name->ident + " 按引用使用了外层变量 "
                        + use.function->captures[0]->name + "，不能作为值使用；请改用匿名函数 func(...) { ... }（按值捕获）");
        }
    }
    currentScope = nullptr;
}

// Private
static const TypeInfo intType(SymbolKind::Int, {});
static const TypeInfo floatType(SymbolKind::Float, {});
static const TypeInfo stringType(SymbolKind::String, {});
static const TypeInfo voidType = [] {
    TypeInfo type(SymbolKind::Invalid, {});
    type.isVoid = true;
    return type;
}();

static const TypeInfo boolType = [] {
    TypeInfo type(SymbolKind::Int, {});
    type.intBits = 1;
    return type;
}();
static const TypeInfo i64Type = [] {
    TypeInfo type(SymbolKind::Int, {});
    type.intBits = 64;
    return type;
}();

static void addBuiltin(Scope& scope, const std::string& name, const std::string& llvmName,
                       const std::vector<TypeInfo>& params, const TypeInfo& returnType,
                       const std::vector<std::string>& paramNames = {})
{
    SymbolInfo info(SymbolKind::Function, name);
    info.llvmName = llvmName;
    info.paramTypes = params;
    if (paramNames.size() == params.size()) info.paramNames = paramNames;
    info.returnType = returnType;
    info.isBuiltin = true;
    scope.declare(name, info);
}

void SemanticAnalyzer::registerBuiltins()
{
    auto declareBuiltin = [&](const std::string& name, const std::string& llvmName,
                              const std::vector<TypeInfo>& params, const TypeInfo& returnType,
                              const std::vector<std::string>& names = {}) {
        addBuiltin(*rootScope, name, llvmName, params, returnType, names);
    };
    // job 与执行器（内建源码里的 std.pool()、std.threads()、std.set_default_executor 用）
    {
        TypeInfo jobType{ SymbolKind::Sync, {}, 0 };
        jobType.className = "job";
        TypeInfo executorType{ SymbolKind::Class, {}, 1 };
        executorType.className = "Executor";
        declareBuiltin("__job_submit", "vlang_job_submit", {jobType, intType}, voidType);
        declareBuiltin("__job_thread", "vlang_job_thread", {jobType}, voidType);
        declareBuiltin("__pool_workers", "vlang_pool_workers", {}, intType);
        declareBuiltin("__set_default", "vlang_set_default_executor", {executorType}, voidType);
        declareBuiltin("__default_executor_object", "vlang_default_executor_object", {}, executorType);
    }
    // 内存监测与环回收（统计值为 i64，由代码生成截断）
    declareBuiltin("memory_stats",      "vlang_memory_stats",      {}, voidType);
    declareBuiltin("live_objects",      "vlang_live_objects",      {}, intType);
    declareBuiltin("live_bytes",        "vlang_live_bytes",        {}, intType);
    declareBuiltin("total_allocs",      "vlang_total_allocs",      {}, intType);
    declareBuiltin("total_freed",       "vlang_total_freed",       {}, intType);
    declareBuiltin("total_collections", "vlang_total_collections", {}, intType);
    declareBuiltin("cycle_threshold",   "vlang_cycle_threshold",   {}, intType);
    declareBuiltin("set_cycle_threshold", "vlang_set_cycle_threshold", {i64Type}, voidType, {"candidates"});
    declareBuiltin("collect_cycles",    "vlang_collect_cycles",    {}, voidType);
    declareBuiltin("pause_cycles",      "vlang_pause_cycles",      {}, voidType);
    declareBuiltin("resume_cycles",     "vlang_resume_cycles",     {}, voidType);
    // 供内建源码使用
    declareBuiltin("__parse_int",  "vlang_parse_int",    {stringType}, i64Type);
    declareBuiltin("__last_ok",    "vlang_last_ok",      {}, boolType);
    TypeInfo stringList(SymbolKind::Vector, {});
    stringList.typeParams.push_back(stringType);
    TypeInfo signalChannel(SymbolKind::Channel, {});
    signalChannel.typeParams.push_back(intType);
    signalChannel.channelCapacity = 16;
    const struct { const char* name; std::vector<TypeInfo> params; TypeInfo returnType; } osFunctions[] = {
        { "errno", {  }, intType },
        { "strerror", { intType }, stringType },
        { "error_kind", { intType }, intType },
        { "args", {  }, stringList },
        { "getenv", { stringType }, stringType },
        { "environ", {  }, stringList },
        { "setenv", { stringType, stringType }, intType },
        { "getpid", {  }, intType },
        { "getuid", {  }, intType },
        { "user_name", { intType }, stringType },
        { "group_name", { intType }, stringType },
        { "chdir", { stringType }, intType },
        { "exit", { intType }, voidType },
        { "getcwd", {  }, stringType },
        { "stdio", { intType }, i64Type },
        { "open", { stringType, stringType }, i64Type },
        { "file_close", { i64Type }, voidType },
        { "file_read", { i64Type, intType }, stringType },
        { "file_read_all", { i64Type }, stringType },
        { "file_readln", { i64Type }, stringType },
        { "file_write", { i64Type, stringType }, intType },
        { "file_read_into", { i64Type, [&]{ TypeInfo b{ SymbolKind::Int, {}, 0 }; b.intBits = 8; b.isUnsigned = true; TypeInfo s{ SymbolKind::Span, {}, 0 }; s.typeParams.push_back(b); return s; }() }, intType },
        { "file_write_bytes", { i64Type, [&]{ TypeInfo b{ SymbolKind::Int, {}, 0 }; b.intBits = 8; b.isUnsigned = true; b.isReadonly = true; TypeInfo s{ SymbolKind::Span, {}, 0 }; s.typeParams.push_back(b); return s; }() }, intType },
        { "file_flush", { i64Type }, intType },
        { "file_seek", { i64Type, i64Type }, intType },
        { "file_is_terminal", { i64Type }, boolType },
        { "stat", { stringType, boolType }, intType },
        { "stat_field", { intType }, i64Type },
        { "list_dir", { stringType }, stringList },
        { "mkdir", { stringType }, intType },
        { "remove", { stringType }, intType },
        { "rename", { stringType, stringType }, intType },
        { "chmod", { stringType, intType }, intType },
        { "chown", { stringType, intType, intType }, intType },
        { "symlink", { stringType, stringType }, intType },
        { "link", { stringType, stringType }, intType },
        { "set_times", { stringType, i64Type, i64Type }, intType },
        { "readlink", { stringType }, stringType },
        { "pipe", {  }, i64Type },
        { "pipe_writer", {  }, i64Type },
        { "start", { stringList, i64Type, i64Type }, intType },
        { "wait", { intType }, intType },
        { "kill", { intType, intType }, intType },
        { "notify", { signalChannel, intType }, intType },
        { "terminal_size", {  }, intType },
        { "raw_mode", { boolType }, intType },
        { "file_fd", { i64Type }, intType },
        { "from_fd", { intType }, i64Type },
    };
    for (const auto& fn : osFunctions) {
        declareBuiltin(std::string("__os_") + fn.name, std::string("vlang_os_") + fn.name, fn.params, fn.returnType);
    }
    TypeInfo byteSpan{ SymbolKind::Span, {}, 0 };
    {
        TypeInfo b{ SymbolKind::Int, {}, 0 };
        b.intBits = 8;
        b.isUnsigned = true;
        byteSpan.typeParams.push_back(b);
    }
    TypeInfo readonlyByteSpan = byteSpan;
    readonlyByteSpan.typeParams[0].isReadonly = true;
    // sys 模块（include/os_module.h 的 sysModuleSource）使用；指针以 i64 地址传递
    const struct { const char* name; std::vector<TypeInfo> params; TypeInfo returnType; } sysFunctions[] = {
        { "mmap", { i64Type, intType, intType, intType, i64Type }, i64Type },
        { "munmap", { i64Type, i64Type }, intType },
        { "ioctl", { intType, i64Type, i64Type }, intType },
        { "poll", { i64Type, i64Type, intType }, intType },
        { "epoll_create", {  }, intType },
        { "epoll_ctl", { intType, intType, intType, i64Type, i64Type }, intType },
        { "epoll_wait", { intType, i64Type, i64Type, intType }, intType },
        { "memfd_create", { stringType, intType }, intType },
        { "fcntl", { intType, intType, i64Type }, intType },
        { "set_nonblocking", { intType, intType }, intType },
        { "set_cloexec", { intType, intType }, intType },
        { "add_seals", { intType, intType }, intType },
        { "get_seals", { intType }, intType },
        { "ftruncate", { intType, i64Type }, intType },
        { "close", { intType }, intType },
        { "read", { intType, byteSpan }, i64Type },
        { "write", { intType, readonlyByteSpan }, i64Type },
        { "eventfd", { intType, intType }, intType },
        { "timerfd_create", { intType }, intType },
        { "timerfd_set", { intType, i64Type, i64Type }, intType },
        { "monotonic_ns", {  }, i64Type },
        { "unix_listen", { stringType, intType, intType }, intType },
        { "unix_connect", { stringType, intType }, intType },
        { "accept", { intType }, intType },
        { "socketpair", { intType }, i64Type },
        { "send_fds", { intType, readonlyByteSpan, i64Type, i64Type }, i64Type },
        { "recv_fds", { intType, byteSpan, i64Type, i64Type }, i64Type },
        { "received_fds", {  }, intType },
    };
    for (const auto& fn : sysFunctions) {
        declareBuiltin(std::string("__sys_") + fn.name, std::string("vlang_sys_") + fn.name, fn.params, fn.returnType);
    }
}

void SemanticAnalyzer::importBuiltinModule(const std::string& name, const std::string& alias)
{
    auto declareBuiltin = [&](const std::string& fnName, const std::string& llvmName,
                              const std::vector<TypeInfo>& params, const TypeInfo& returnType,
                              const std::vector<std::string>& names = {}) {
        addBuiltin(*moduleScope, fnName, llvmName, params, returnType, names);
    };
    if (name == "std") {
        declareBuiltin("std.clock_ms", "vlang_clock_ms", {}, floatType);
        declareBuiltin("std.time",     "vlang_time",     {}, i64Type);
        declareBuiltin("std.format_time", "vlang_format_time", {i64Type, stringType}, stringType, {"when", "fmt"});
        declareBuiltin("std.sleep_ms", "vlang_sleep_ms", {intType}, voidType, {"ms"});
        {
            // std.after(ms)：ms 毫秒后收到一个 true 的 channel，用于 select 的超时分支
            TypeInfo boolType{ SymbolKind::Int, {}, 0 };
            boolType.intBits = 1;
            boolType.isUnsigned = true;
            TypeInfo timerChannel{ SymbolKind::Channel, {} };
            timerChannel.typeParams.push_back(boolType);
            declareBuiltin("std.after", "vlang_after", {i64Type}, timerChannel, {"ms"});
        }
        declareBuiltin("std.rand",     "vlang_rand",     {},        intType);
        declareBuiltin("std.srand",    "vlang_srand",    {intType}, voidType, {"seed"});
        declareBuiltin("std.thread_allocs",   "vlang_thread_allocs",   {}, i64Type);
        declareBuiltin("std.thread_frees",    "vlang_thread_frees",    {}, i64Type);
        declareBuiltin("std.thread_retains",  "vlang_thread_retains",  {}, i64Type);
        declareBuiltin("std.thread_releases", "vlang_thread_releases", {}, i64Type);
        if (SymbolInfo* f = moduleScope->lookup("__counters_enabled")) moduleScope->alias("std.counters_enabled", f);
        if (SymbolInfo* f = moduleScope->lookup("__set_counters")) moduleScope->alias("std.set_counters", f);
        if (SymbolInfo* f = moduleScope->lookup("__reset_counters")) moduleScope->alias("std.reset_counters", f);
        if (SymbolInfo* f = moduleScope->lookup("__alloc_counters")) moduleScope->alias("std.alloc_counters", f);
        {
            // std.parallel_for(lo, hi, grain) func(a: int, b: int) { ... }：[lo, hi) 按 grain 切成块并行执行
            TypeInfo body = makeFuncType(voidType, { intType, intType });
            declareBuiltin("std.parallel_for", "vlang_parallel_for", {intType, intType, intType, body}, voidType, {"lo", "hi", "grain", "body"});
            // parallel_chunks / parallel_reduce 是内建源码里的泛型函数
            if (SymbolInfo* f = moduleScope->lookup("__parallel_chunks")) moduleScope->alias("std.parallel_chunks", f);
            if (SymbolInfo* f = moduleScope->lookup("__parallel_reduce")) moduleScope->alias("std.parallel_reduce", f);
            // 执行器：std.pool()、std.threads()、std.set_default_executor(ex)，以及 parallel_*(..., on: ex)
            for (const char* n : { "parallel_for_on", "parallel_chunks_on", "parallel_reduce_on", "pool", "threads",
                                   "set_default_executor", "default_executor" }) {
                if (SymbolInfo* f = moduleScope->lookup(std::string("__") + n)) moduleScope->alias(std::string("std.") + n, f);
            }
        }
    } else if (name == "arch.neon" || name == "arch.rvv") {
        // 任何架构上都可以导入（调用写在 @if (arch == ...) 里）；调用处检查架构和扩展
        const std::string module = name.substr(5);
        forEachArchFn(module, [&](const std::string& fn, const std::string& llvmName, const std::vector<TypeInfo>& params,
                                  const TypeInfo& result, const std::string& feature) {
            declareBuiltin(alias + "." + fn, llvmName, params, result);
            archFnNeeds[llvmName] = { feature, archModuleArch(module) };
        });
    } else if (name == "cpu") {
        // cpu.has("v")：运行这个程序的 CPU 有没有这个扩展；字符串在语义分析时换成编号
        declareBuiltin("cpu.has", "vlang_cpu_has", {intType}, boolType, {"feature"});
        declareBuiltin("cpu.vector_bytes", "vlang_cpu_vector_bytes", {}, intType);
    } else if (name == "net") {
        declareBuiltin("net.tcp_listen",  "vlang_net_tcp_listen",  {intType},               intType, {"port"});
        declareBuiltin("net.tcp_accept",  "vlang_net_tcp_accept",  {intType},               intType, {"fd"});
        declareBuiltin("net.tcp_connect", "vlang_net_tcp_connect", {stringType, intType},    intType, {"host", "port"});
        declareBuiltin("net.tcp_send",    "vlang_net_tcp_send",    {intType, stringType},    intType, {"fd", "data"});
        declareBuiltin("net.tcp_recv",    "vlang_net_tcp_recv",    {intType, intType},       stringType, {"fd", "max"});
        declareBuiltin("net.close",       "vlang_net_close",       {intType},               voidType, {"fd"});
        declareBuiltin("net.udp_socket",  "vlang_net_udp_socket",  {},                      intType);
        declareBuiltin("net.udp_bind",    "vlang_net_udp_bind",    {intType, intType},       intType, {"fd", "port"});
        declareBuiltin("net.udp_sendto",  "vlang_net_udp_sendto",  {intType, stringType, intType, stringType}, intType, {"fd", "host", "port", "data"});
        declareBuiltin("net.udp_recvfrom","vlang_net_udp_recvfrom",{intType, intType},       stringType, {"fd", "max"});
    }
}

void SemanticAnalyzer::enterModule(Program& module)
{
    currentScope = moduleScope = module.scope;
    currentFileId = module.fileId;
}

// 登记一个源文件的顶层符号；类型中的类名此时尚未解析
void SemanticAnalyzer::declareModule(Program& module)
{
    // error 属于内建声明，直接放在根作用域
    const bool isPrelude = module.moduleName == "error";
    module.scope = isPrelude ? rootScope.get() : rootScope->createChild();
    enterModule(module);
    if (!isPrelude) {
        // 声明程序名为一个特殊符号
        declareSymbol(module.name->ident, SymbolInfo{ SymbolKind::Program, module.name->ident });
    }
    const std::string prefix = module.moduleName.empty() || isPrelude ? "" : module.moduleName + ".";
    auto isTaken = [&](const ASTNode& node, const std::string& name, const std::string& what) {
        if (name == "error" && !isPrelude) {
            reportError(node, "error 是内建类型，不能重新定义");
            return true;
        }
        if (isReservedFunction(name) && !isPrelude) {
            reportError(node, name + " 是内置函数，不能重新定义");
            return true;
        }
        if (!checkSameScopeSymbolExists(name)) return false;
        reportError(node, what + "重定义：" + name);
        return true;
    };

    for (auto& ext : module.externFuncs) {
        ext->scope = currentScope;
        const std::string& name = ext->name->ident;
        if (isTaken(*ext, name, "外部函数")) continue;
        SymbolInfo info(SymbolKind::Function, name);
        info.llvmName = ext->linkName.empty() ? name : ext->linkName;
        info.isExtern = true;
        info.isVariadic = ext->isVariadic;
        declareSymbol(name, info);
    }
    for (auto& enumDecl : module.enums) {
        enumDecl->scope = currentScope;
        const std::string shortName = enumDecl->name;
        if (isTaken(*enumDecl, shortName, "枚举")) continue;
        if (enumDecl->underlyingType.kind != SymbolKind::Int || enumDecl->underlyingType.intBits == 1) {
            reportError(*enumDecl, "枚举底层类型必须是整数类型（如 i8/u8/i32/i64 等）");
            enumDecl->underlyingType = TypeInfo{ SymbolKind::Int, {}, 0 };
        }
        enumDecl->name = prefix + shortName;
        SymbolInfo enumSym(SymbolKind::Enum, enumDecl->name);
        enumSym.className = enumDecl->name;
        enumSym.intBits = enumDecl->underlyingType.intBits;
        enumSym.isUnsigned = enumDecl->underlyingType.isUnsigned;
        declareSymbol(shortName, enumSym);
        enumSymbols[enumDecl->name] = currentScope->lookupLocal(shortName);
        enumDecls[enumDecl->name] = enumDecl.get();

        // 检查是否包含带负载的变体
        enumDecl->hasPayload = std::any_of(enumDecl->variants.begin(), enumDecl->variants.end(),
                                           [](const EnumVariant& v) { return !v.fields.empty(); });
        if (enumDecl->hasPayload) {
            TaggedEnumLayout tlayout;
            tlayout.name = enumDecl->name;
            uint32_t tag = 0;
            std::set<std::string> seenVariants;
            auto& vmap = enumVariantSymbols[enumDecl->name];
            for (auto& v : enumDecl->variants) {
                if (!seenVariants.insert(v.name).second) {
                    reportErrorAt("语义分析", v.lineno, v.column, "枚举 " + shortName + " 成员重定义：" + v.name);
                    continue;
                }
                if (v.valueExpr) {
                    reportErrorAt("语义分析", v.lineno, v.column, "带负载的枚举不支持显式指定整数值：" + v.name);
                }
                v.value = static_cast<int64_t>(tag);
                tlayout.variants.push_back({ v.name, tag, v.fields, nullptr });
                if (v.fields.empty()) {
                    SymbolInfo vinfo(SymbolKind::Enum, v.name);
                    vinfo.className = enumDecl->name;
                    vinfo.intBits = 32;
                    vinfo.isConst = true;
                    vinfo.hasConstValue = true;
                    vinfo.constIntValue = static_cast<int64_t>(tag);
                    vmap.emplace(v.name, std::move(vinfo));
                }
                tag += 1;
            }
            taggedEnumLayouts[enumDecl->name] = std::move(tlayout);
            continue;
        }

        std::set<std::string> seenVariants;
        int64_t nextVal = 0;
        std::vector<int64_t> validVals;
        auto& vmap = enumVariantSymbols[enumDecl->name];
        for (auto& v : enumDecl->variants) {
            if (!seenVariants.insert(v.name).second) {
                reportErrorAt("语义分析", v.lineno, v.column, "枚举 " + shortName + " 成员重定义：" + v.name);
                continue;
            }
            if (v.valueExpr) {
                // 解析显式整型常量取值（支持整数、负号/位运算及同枚举先前成员）
                int64_t evalVal = 0;
                std::function<bool(const Expr*, int64_t&)> evalEnumInt = [&](const Expr* e, int64_t& out) -> bool {
                    if (!e) return false;
                    if (auto* n = dynamic_cast<const NumberExpr*>(e)) { out = n->value; return true; }
                    if (auto* u = dynamic_cast<const UnaryExpr*>(e)) {
                        int64_t r = 0;
                        if (!evalEnumInt(u->rhs.get(), r)) return false;
                        if (u->op == '+') { out = r; return true; }
                        if (u->op == '-') { out = -r; return true; }
                        if (u->op == '~') { out = ~r; return true; }
                        return false;
                    }
                    if (auto* b = dynamic_cast<const BinaryExpr*>(e)) {
                        int64_t l = 0, r = 0;
                        if (!evalEnumInt(b->lhs.get(), l) || !evalEnumInt(b->rhs.get(), r)) return false;
                        switch (b->op) {
                        case '+': out = l + r; return true;
                        case '-': out = l - r; return true;
                        case '*': out = l * r; return true;
                        case '/': if (r == 0) return false; out = l / r; return true;
                        case '%': if (r == 0) return false; out = l % r; return true;
                        case '&': out = l & r; return true;
                        case '|': out = l | r; return true;
                        case '^': out = l ^ r; return true;
                        case 'l': out = l << (r & 63); return true;
                        case 'r': out = l >> (r & 63); return true;
                        default: return false;
                        }
                    }
                    if (auto* id = dynamic_cast<const IdentExpr*>(e)) {
                        auto it = vmap.find(id->ident);
                        if (it != vmap.end()) { out = it->second.constIntValue; return true; }
                    }
                    return false;
                };
                if (!evalEnumInt(v.valueExpr.get(), evalVal)) {
                    reportErrorAt("语义分析", v.lineno, v.column, "枚举成员取值必须是编译期整数常量：" + v.name);
                } else {
                    nextVal = evalVal;
                }
            }
            v.value = nextVal;
            validVals.push_back(v.value);
            nextVal += 1;

            SymbolInfo vinfo(SymbolKind::Enum, v.name);
            vinfo.className = enumDecl->name;
            vinfo.intBits = enumDecl->underlyingType.intBits;
            vinfo.isUnsigned = enumDecl->underlyingType.isUnsigned;
            vinfo.isConst = true;
            vinfo.hasConstValue = true;
            vinfo.constIntValue = v.value;
            vmap.emplace(v.name, std::move(vinfo));
            bareEnumHints[moduleScope][v.name] = shortName + "." + v.name;
        }
        enumValidValues[enumDecl->name] = std::move(validVals);
    }
    for (auto& cd : module.constDecls) {
        cd->scope = currentScope;
        const std::string& name = cd->name->ident;
        if (isTaken(*cd, name, "常量")) continue;
        SymbolInfo info{ name, cd->name->type };
        info.isConst = true;
        info.declFileId = cd->fileId;
        info.declLine = cd->lineno;
        info.declCol = cd->column;
        info.declEndCol = cd->endColumn > 0 ? cd->endColumn : cd->column;
        declareSymbol(name, info);
    }
    for (auto& iface : module.interfaces) {
        iface->scope = currentScope;
        const std::string shortName = iface->name;
        if (isTaken(*iface, shortName, "接口")) continue;
        iface->name = prefix + shortName;
        declareSymbol(shortName, SymbolInfo{ SymbolKind::Class, iface->name });
        interfaceDecls[iface->name] = iface.get();
        interfaceMethods[iface->name]; // 方法在 registerClasses 开始时解析
    }
    for (auto& cls : module.classes) {
        const std::string shortName = cls->name->ident;
        cls->scope = currentScope;
        if (cls->isStruct) {
            if (!cls->ctors.empty()) reportError(*cls->ctors[0], "struct/union 不支持构造函数，请使用具名构造或普通函数");
            if (cls->dtor) reportError(*cls->dtor, "struct/union 不支持析构函数");
            if (cls->customAlign > 0 && (cls->customAlign & (cls->customAlign - 1)) != 0) {
                reportError(*cls, "@align 的对齐值必须是 2 的幂");
            }
        } else if (cls->dtor && cls->dtor->name->ident != shortName) {
            reportError(*cls->dtor, "析构函数名称必须与类名一致");
        }
        if (isTaken(*cls, shortName, cls->isUnion ? "联合体" : cls->isStruct ? "结构体" : "类")) continue;
        cls->name->ident = prefix + shortName; // 此后使用全局唯一的名称
        if (!cls->typeParams.empty()) {
            // 泛型模板：只登记名字，按类型实参实例化
            SymbolInfo templ{ SymbolKind::Class, cls->name->ident };
            templ.genericClass = cls.get();
            declareSymbol(shortName, templ);
            genericClassModules[cls.get()] = &module;
            std::set<std::string> seen;
            for (const auto& param : cls->typeParams) {
                if (!seen.insert(param.className).second) reportError(*cls, "类型参数重名：" + param.className);
            }
            continue;
        }
        if (cls->isStruct) {
            structTypeNames.insert(cls->name->ident);
            if (cls->isUnion) unionTypeNames.insert(cls->name->ident);
            if (cls->isPacked) structPackedMap[cls->name->ident] = true;
            if (cls->customAlign > 0) structAlignMap[cls->name->ident] = cls->customAlign;
        }
        declareSymbol(shortName, SymbolInfo{ SymbolKind::Class, cls->name->ident });
        classSymbols[cls->name->ident] = currentScope->lookupLocal(shortName);
        classDecls[cls->name->ident] = cls.get();
    }
    for (auto& func : module.functions) {
        const std::string& name = func->name->ident;
        func->scope = currentScope;
        if (isTaken(*func, name, "函数 ")) continue;
        if (!func->typeParams.empty()) {
            genericModules[func.get()] = &module;
            if (func->isExportC || !func->linkName.empty()) reportError(*func, "泛型函数不能使用 export \"C\" 或 @link_name");
            std::set<std::string> seen;
            for (const auto& param : func->typeParams) {
                if (!seen.insert(param.className).second) reportError(*func, "类型参数重名：" + param.className);
            }
        }
        SymbolInfo info{ name, *func };
        // export "C" 或 @link_name 使用未修饰的 C 符号名；其余加前缀避免覆盖 C 库符号
        if (!func->linkName.empty()) info.llvmName = func->linkName;
        else if (func->isExportC) info.llvmName = name;
        else info.llvmName = !prefix.empty() ? prefix + name : name == "main" ? "__vlang_user_main" : "vl." + name;
        declareSymbol(name, info);
        if (name != "main") continue;
        if (!module.moduleName.empty()) reportError(*func, "被导入的文件不能包含 main：" + module.moduleName);
        if (func->params) reportError(*func, "main 没有参数，命令行参数请使用 os.args()");
    }
}

// 以 "模块名.成员" 的形式引入其他文件的顶层符号
void SemanticAnalyzer::linkImports(Program& module)
{
    enterModule(module);
    std::map<std::string, std::string> aliases;
    for (const auto& import : module.imports) {
        const std::string alias = import.alias.empty() ? lastSegment(import.path) : import.alias;
        auto [it, inserted] = aliases.emplace(alias, import.path);
        moduleAliases[moduleScope].insert(alias);
        if (!inserted) {
            if (it->second != import.path) {
                reportErrorAt("语义分析", import.lineno, import.column,
                              "导入的模块重名：" + import.path + " 与 " + it->second + " 都以 " + alias + " 访问；"
                              "可以给其中一个起别名，例如 import " + import.path + " as " + alias + "2;");
            }
            continue;
        }
        if (isBuiltinModule(import.path)) {
            importBuiltinModule(import.path, alias);
            continue;
        }
        if (!import.module) continue; // 加载时已报告
        auto expose = [&](const std::string& name, bool isPub) {
            if (SymbolInfo* symbol = import.module->scope->lookupLocal(name)) {
                moduleScope->alias(alias + "." + name, symbol);
                if (!isPub) privateAliases[moduleScope].insert(alias + "." + name);
            }
        };
        for (const auto& ext : import.module->externFuncs) expose(ext->name->ident, ext->isPub);
        for (const auto& func : import.module->functions) expose(func->name->ident, func->isPub);
        for (const auto& cls : import.module->classes) expose(lastSegment(cls->name->ident), cls->isPub);
        for (const auto& enumDecl : import.module->enums) {
            const std::string enumShort = lastSegment(enumDecl->name);
            expose(enumShort, enumDecl->isPub);
            for (const auto& v : enumDecl->variants) {
                bareEnumHints[moduleScope][alias + "." + v.name] = alias + "." + enumShort + "." + v.name;
            }
        }
        for (const auto& cd : import.module->constDecls) expose(cd->name->ident, cd->isPub);
        for (const auto& iface : import.module->interfaces) expose(lastSegment(iface->name), iface->isPub);
    }
}

// 使用其他模块里没有写 pub 的声明：过渡期内是警告，之后会是错误。同一文件里同一个名字只提示一次
void SemanticAnalyzer::checkPub(const ASTNode& node, const std::string& qualified)
{
    if (qualified.find('.') == std::string::npos) return;
    auto it = privateAliases.find(moduleScope);
    if (it == privateAliases.end() || !it->second.count(qualified)) return;
    if (!warnedPrivate.insert({ moduleScope, qualified }).second) return;
    const std::string module = qualified.substr(0, qualified.find('.'));
    reportWarningAt(node, "语义分析", qualified + " 在模块 " + module + " 中没有声明 pub；只有写了 pub 的顶层声明才能在模块外使用"
                                     "（现在是警告，下一个版本起是错误；可以用 tools/migrate_pub.py 给模块补上 pub）");
}

SymbolInfo* SemanticAnalyzer::resolveClass(const std::string& name)
{
    SymbolInfo* symbol = moduleScope->lookup(name);
    return symbol && symbol->kind == SymbolKind::Class && !symbol->genericClass ? symbol : nullptr;
}

void SemanticAnalyzer::resolveType(const ASTNode& node, TypeInfo& type, bool allowTuple)
{
    const int level = type.pointerLevel;
    if (type.kind == SymbolKind::Class) checkPub(node, type.className);
    // 不带类型参数的同步类型名（mutex、condvar、once 等）：没有同名的用户类型时是内建类型
    if (type.kind == SymbolKind::Class && type.typeParams.empty() && type.pointerLevel == 1) {
        static const std::set<std::string> plainSync{ "mutex", "rwlock", "condvar", "once", "cancel_token", "atomic", "job" };
        if (plainSync.count(type.className) && !moduleScope->lookup(type.className)) {
            if (type.className == "atomic") {
                reportError(node, "atomic 需要类型参数，例如 atomic<int>");
            }
            const std::string kind = type.className;
            const bool isConst = type.isConst, isReadonly = type.isReadonly;
            type = TypeInfo{ SymbolKind::Sync, {}, 0 };
            type.className = kind;
            type.isConst = isConst;
            type.isReadonly = isReadonly;
            return;
        }
    }
    // 泛型实例中的类型参数：换成代入的类型，保留 const / readonly
    if (type.kind == SymbolKind::Class && type.typeParams.empty()) {
        if (SymbolInfo* alias = moduleScope->lookup(type.className); alias && alias->kind == SymbolKind::TypeAlias) {
            const bool isConst = type.isConst, isReadonly = type.isReadonly;
            type = alias->returnType;
            type.isConst = type.isConst || isConst;
            type.isReadonly = type.isReadonly || isReadonly;
            return;
        }
    }
    if (isTupleType(type)) {
        for (auto& element : type.typeParams) {
            resolveType(node, element);
            if (element.isVoid) reportError(node, "多返回值中不能包含 void");
        }
        if (!allowTuple) reportError(node, "多个值只能作为函数的返回类型");
        type = makeTupleType(std::move(type.typeParams));
        return;
    }
    if (type.kind == SymbolKind::Class && type.className.starts_with("func(")) {
        for (size_t i = 0; i < type.typeParams.size(); ++i) resolveType(node, type.typeParams[i], i == 0);
        const std::vector<TypeInfo> params(type.typeParams.begin() + 1, type.typeParams.end());
        type = makeFuncType(type.typeParams[0], params);
        type.pointerLevel = level;
        return;
    }
    if (isCFuncType(type)) {
        for (size_t i = 0; i < type.typeParams.size(); ++i) {
            TypeInfo& t = type.typeParams[i];
            resolveType(node, t);
            if (i == 0 && t.isVoid) continue;
            const bool scalar = t.pointerLevel == 0 && (t.kind == SymbolKind::Int || t.kind == SymbolKind::Float || t.isFloat);
            const bool plainEnum = t.kind == SymbolKind::Enum && !isTaggedEnumType(t);
            if (!scalar && !plainEnum && !isRawPtrType(t) && !isCFuncType(t)) {
                reportError(node, std::string("extern \"C\" func 的") + (i == 0 ? "返回类型" : "参数类型")
                                  + "只能是整数、浮点、无负载的枚举、rawptr<T> 或 extern \"C\" func，实际为 " + describeType(t));
            }
        }
        return;
    }
    for (auto& param : type.typeParams) {
        resolveType(node, param);
        if (type.kind != SymbolKind::Simd && containsScalableSimd(param)) {
            reportError(node, "simd<T> 没有编译期大小，只能用作局部变量、参数和返回值，不能放进 " + describeType(type));
        }
        if (type.kind != SymbolKind::Span && containsSpan(param)) {
            reportError(node, "span<T> 只能用作函数参数和局部变量，不能存放在容器、数组或元组中");
        }
    }
    if (type.kind == SymbolKind::Channel && !type.typeParams.empty() && unsafeDepth == 0) {
        std::string found;
        if (containsMutableContainer(type.typeParams[0], found)) {
            reportError(node, "channel 不能传递可变容器 " + found
                              + "；多个任务共享同一容器会产生数据竞争，请改用 mutex<" + found + "> 或在 unsafe 块中使用");
        }
    }
    if (type.kind == SymbolKind::Simd) {
        if (const std::string why = simdTypeProblem(type); !why.empty()) {
            reportError(node, why);
        } else if (type.lanes == -1) {
            type.lanes = scalableSimdLanes(type.typeParams[0]);
        }
        if (type.lanes < 0 && !type.dims.empty()) {
            reportError(node, describeType(type) + " 没有编译期大小，不能做数组的元素");
        }
    }
    if (type.kind == SymbolKind::Sync && type.className == "atomic" && !type.typeParams.empty()) {
        const TypeInfo& value = type.typeParams[0];
        if (value.kind != SymbolKind::Int || value.pointerLevel != 0 || value.intBits > 64) {
            reportError(node, "atomic<T> 只支持整数和 bool，不支持 " + describeType(value)
                              + "；其他类型请用 mutex<T>");
        }
    }
    if (type.kind == SymbolKind::Sync && evalComptimeFlag("freestanding")) {
        reportError(node, type.className + " 依赖线程，freestanding 模式下不可用");
    }
    if (type.kind == SymbolKind::Weak && !type.typeParams.empty() && structTypeNames.count(type.typeParams[0].className)) {
        reportError(node, "weak 只能用于 class 引用类型，不能用于值类型：" + type.typeParams[0].className);
    }
    if (type.kind != SymbolKind::Class) return;
    SymbolInfo* templ = moduleScope->lookup(type.className);
    const ClassDecl* templDecl = !templ || templ->kind != SymbolKind::Class ? nullptr
                                 : templ->genericClass                     ? templ->genericClass
                                 : !type.typeParams.empty()                ? templ->instanceOf
                                                                           : nullptr;
    if (templDecl) {
        const ClassDecl& decl = *templDecl;
        if (type.typeParams.size() != decl.typeParams.size()) {
            const std::string shortName = type.className;
            reportError(node, type.typeParams.empty()
                                  ? shortName + " 是泛型类型，需要写出类型实参，例如 " + shortName + "<int>"
                                  : shortName + " 需要 " + std::to_string(decl.typeParams.size()) + " 个类型实参，实际给出 "
                                        + std::to_string(type.typeParams.size()) + " 个");
            return;
        }
        for (const auto& arg : type.typeParams) {
            if (arg.isVoid) {
                reportError(node, "类型实参不能是 void");
                return;
            }
        }
        const std::string name = instantiateClass(node, decl, type.typeParams);
        if (name.empty()) return;
        type.className = name;
        type.typeParams.clear();
        type.pointerLevel = structTypeNames.count(name) ? 0 : level;
        return;
    }
    if (!type.typeParams.empty()) {
        reportError(node, type.className + " 不是泛型类型，不能给出类型实参");
        return;
    }
    if (SymbolInfo* cls = resolveClass(type.className)) {
        type.className = cls->className;
        if (structTypeNames.count(cls->className)) type.pointerLevel = 0;
    } else if (SymbolInfo* sym = moduleScope->lookup(type.className); sym && sym->kind == SymbolKind::Enum) {
        type.kind = SymbolKind::Enum;
        type.pointerLevel = 0;
        type.className = sym->className;
        type.intBits = sym->intBits;
        type.isUnsigned = sym->isUnsigned;
    } else {
        reportError(node, "未知的类型：" + type.className + replacementHint(type.className));
    }
}

void SemanticAnalyzer::resolveParams(const ParamList* params)
{
    if (!params) return;
    for (const auto& param : params->params) resolveType(*param, param->type);
}

// 默认值在每个调用处复制一份：只能是字面量（调用方的作用域里看不到被调用者的名字）
static std::unique_ptr<Expr> copyLiteral(const Expr* expr, const ASTNode& at)
{
    std::unique_ptr<Expr> copy;
    if (auto* n = dynamic_cast<const NumberExpr*>(expr)) copy = std::make_unique<NumberExpr>(n->value, n->intBits);
    else if (auto* f = dynamic_cast<const FloatNumberExpr*>(expr)) copy = std::make_unique<FloatNumberExpr>(f->value);
    else if (auto* str = dynamic_cast<const StringLiteralExpr*>(expr)) copy = std::make_unique<StringLiteralExpr>(str->value);
    else if (dynamic_cast<const NilExpr*>(expr)) copy = std::make_unique<NilExpr>();
    if (copy) {
        copy->fileId = at.fileId;
        copy->lineno = at.lineno;
        copy->column = at.column;
        copy->endLine = at.endLine;
        copy->endColumn = at.endColumn;
    }
    return copy;
}

// 解析继承关系，并按父类在前的顺序登记全部类
void SemanticAnalyzer::registerClasses(const std::vector<Program*>& modules)
{
    // 接口的方法签名先于类解析：类登记时要检查是否实现了接口
    for (auto* module : modules) {
        enterModule(*module);
        for (auto& iface : module->interfaces) {
            if (interfaceDecls[iface->name] != iface.get()) continue;
            auto& methods = interfaceMethods[iface->name];
            auto& returns = classMethodReturnTypes[iface->name];
            for (auto& method : iface->methods) {
                resolveParams(method->params.get());
                resolveDefaults(method->params.get(), "接口方法");
                resolveType(*method, method->returnType, true);
                if (returns.count(method->name)) {
                    reportError(*method, "接口方法重定义：" + method->name);
                    continue;
                }
                methods.push_back({ method->name, paramTypesOf(method->params.get()), method->returnType });
                returns[method->name] = method->returnType;
            }
        }
    }
    std::vector<ClassDecl*> classes;
    for (auto* module : modules) {
        enterModule(*module);
        for (auto& cls : module->classes) {
            const std::string& name = cls->name->ident;
            auto known = classDecls.find(name);
            if (known == classDecls.end() || known->second != cls.get()) continue; // 重定义
            classes.push_back(cls.get());
            if (!cls->baseClass) continue;
            const std::string base = resolveBaseClass(*cls);
            if (!base.empty()) classBases[name] = base;
        }
    }
    for (auto* cls : classes) {
        const std::string& name = cls->name->ident;
        size_t steps = 0;
        for (auto it = classBases.find(name); it != classBases.end() && steps <= classes.size(); ++steps) {
            it = classBases.find(it->second);
        }
        if (steps > classes.size()) {
            reportError(*cls, "类 " + name + " 的继承关系形成了环");
            classBases.erase(name);
        }
    }
    for (auto* cls : classes) {
        auto base = classBases.find(cls->name->ident);
        if (base != classBases.end()) classChildren[base->second].push_back(cls->name->ident);
    }

    for (auto* cls : classes) registerClassOnce(*cls);
    // 登记过程中实例化的泛型类型（实例化时它们的父类已经先实例化）
    classesRegistered = true;
    for (size_t i = 0; i < classInstances.size(); ++i) {
        registerClassOnce(*classInstances[i].cls);
        classes.push_back(classInstances[i].cls.get());
    }
    checkClassLayouts(classes);
    for (const auto& check : deferredConstraints) checkConstraints(check);
    deferredConstraints.clear();
}

// 按父类在前的顺序登记一个类
void SemanticAnalyzer::registerClassOnce(ClassDecl& cls)
{
    if (!registeredClassNames.insert(cls.name->ident).second) return;
    auto base = classBases.find(cls.name->ident);
    if (base != classBases.end() && classDecls.count(base->second)) registerClassOnce(*classDecls[base->second]);
    Scope* savedModule = moduleScope;
    Scope* savedCurrent = currentScope;
    const int savedFile = currentFileId;
    currentScope = moduleScope = cls.scope;
    currentFileId = cls.fileId;
    registerClass(cls);
    moduleScope = savedModule;
    currentScope = savedCurrent;
    currentFileId = savedFile;
}

std::string SemanticAnalyzer::resolveBaseClass(ClassDecl& cls)
{
    const std::string& baseName = cls.baseClass->ident;
    if (!cls.baseTypeArgs.empty()) {
        TypeInfo base{ SymbolKind::Class, {}, 1, false, baseName };
        base.typeParams = cls.baseTypeArgs;
        resolveType(*cls.baseClass, base);
        if (base.kind != SymbolKind::Class || !classSymbols.count(base.className)) return "";
        if (structTypeNames.count(base.className)) {
            reportError(*cls.baseClass, "不能继承 struct：" + describeType(base));
            return "";
        }
        return base.className;
    }
    checkPub(*cls.baseClass, baseName);
    if (SymbolInfo* base = resolveClass(baseName)) {
        if (interfaceMethods.count(base->className)) {
            reportError(*cls.baseClass, baseName + " 是接口，请写作 implements " + baseName);
            return "";
        }
        return base->className;
    }
    if (SymbolInfo* templ = moduleScope->lookup(baseName); templ && templ->genericClass) {
        reportError(*cls.baseClass, baseName + " 是泛型类型，需要写出类型实参，例如 " + baseName + "<int>");
    } else {
        reportError(*cls.baseClass, "未知的父类：" + baseName);
    }
    return "";
}

// 登记类的字段布局、方法表与构造函数；父类已登记
void SemanticAnalyzer::registerClass(ClassDecl& cls)
{
    const std::string& name = cls.name->ident;
    SymbolInfo& info = *classSymbols[name];
    auto& layout = classFieldLayouts[name];
    auto& methodNames = classMethodNames[name];
    auto& impls = classMethodImpls[name];

    auto baseIt = classBases.find(name);
    const bool hasBase = baseIt != classBases.end();
    if (hasBase) {
        const std::string& base = baseIt->second;
        const SymbolInfo& baseInfo = *classSymbols[base];
        info.classFields = baseInfo.classFields;
        info.methodParamTypes = baseInfo.methodParamTypes;
        info.methodParamLists = baseInfo.methodParamLists;
        info.methodReturnTypes = baseInfo.methodReturnTypes;
        layout = classFieldLayouts[base];
        methodNames = classMethodNames[base];
        impls = classMethodImpls[base];
    }

    std::vector<std::string> ownFields;
    for (auto& field : cls.fields) {
        const std::string& fieldName = field->name->ident;
        resolveType(*field, field->type);
        field->name->type = field->type;
        if (std::any_of(info.classFields.begin(), info.classFields.end(), [&](const auto& f) { return f.first == fieldName; })) {
            const bool own = std::find(ownFields.begin(), ownFields.end(), fieldName) != ownFields.end();
            reportError(*field, own ? "字段重定义：" + fieldName : "字段与父类 " + baseIt->second + " 的字段重名：" + fieldName);
            continue;
        }
        ownFields.push_back(fieldName);
        if (containsScalableSimd(field->type)) {
            reportError(*field, "simd<T> 没有编译期大小，不能做字段；字段请用 simd<T, N>");
        }
        if (containsSpan(field->type)) {
            reportError(*field, "span<T> 只能用作函数参数和局部变量，不能存放在字段中：" + fieldName);
        }
        if ((cls.isPacked || cls.isUnion) && ownsResource(field->type)) {
            reportError(*field, std::string(cls.isUnion ? "union" : "@packed struct")
                                + " 不能包含字符串、引用或容器等受管字段：" + fieldName);
        }
        info.classFields.emplace_back(fieldName, field->type);
        layout.emplace_back(fieldName, field->type);
    }
    info.hasDestructor = static_cast<bool>(cls.dtor);

    std::vector<std::string> ownMethods;
    for (auto& method : cls.methods) {
        resolveParams(method->params.get());
        resolveDefaults(method->params.get());
        resolveType(*method, method->returnType, true);
        if (method->isOperator) checkOperatorDecl(*method);
        const std::string& methodName = method->name->ident;
        if (std::find(ownMethods.begin(), ownMethods.end(), methodName) != ownMethods.end()) {
            reportError(*method, "方法重定义：" + methodName);
            continue;
        }
        ownMethods.push_back(methodName);
        const std::vector<TypeInfo> params = paramTypesOf(method->params.get());
        const bool inherited = impls.count(methodName);
        if (inherited) {
            const TypeInfo mine = makeFuncType(method->returnType, params);
            const TypeInfo theirs = makeFuncType(info.methodReturnTypes[methodName], info.methodParamTypes[methodName]);
            if (!method->isOverride) {
                reportError(*method, "方法 " + methodName + " 重写了父类的方法，需要写作 override func " + methodName);
            } else if (mine.className != theirs.className) {
                reportError(*method, "重写的方法 " + methodName + " 签名与父类不一致：父类为 " + theirs.className
                                     + "，此处为 " + mine.className);
            }
        } else {
            if (method->isOverride) {
                reportError(*method, hasBase ? "父类 " + baseIt->second + " 中没有可重写的方法：" + methodName
                                             : "类 " + name + " 没有父类，方法 " + methodName + " 不能使用 override");
            }
            methodNames.push_back(methodName);
        }
        impls[methodName] = name + "." + methodName;
        info.methodParamTypes[methodName] = params;
        info.methodParamLists[methodName] = method->params.get();
        info.methodReturnTypes[methodName] = method->returnType;
    }
    classMethodReturnTypes[name] = info.methodReturnTypes;

    // implements：检查每个接口方法都有签名一致的实现（可以继承自父类）
    for (const auto& ifaceName : cls.interfaces) {
        checkPub(*ifaceName, ifaceName->ident);
        SymbolInfo* symbol = resolveClass(ifaceName->ident);
        if (!symbol || !interfaceMethods.count(symbol->className)) {
            reportError(*ifaceName, (symbol ? ifaceName->ident + " 不是接口" : "未知的接口：" + ifaceName->ident)
                                    + "；implements 后只能写接口");
            continue;
        }
        const std::string& iface = symbol->className;
        auto& list = classInterfaces[name];
        if (std::find(list.begin(), list.end(), iface) != list.end()) {
            reportError(*ifaceName, "重复实现接口：" + ifaceName->ident);
            continue;
        }
        list.push_back(iface);
        for (const auto& m : interfaceMethods[iface]) {
            const std::string wanted = makeFuncType(m.returnType, m.params).className;
            auto params = info.methodParamTypes.find(m.name);
            if (params == info.methodParamTypes.end()) {
                reportError(cls, std::string(cls.isStruct ? "struct " : "类 ") + name + " 声明实现 " + ifaceName->ident
                                 + "，但缺少方法 " + m.name + "：" + wanted);
                continue;
            }
            const std::string actual = makeFuncType(info.methodReturnTypes[m.name], params->second).className;
            if (actual != wanted) {
                reportError(cls, name + "." + m.name + " 与接口 " + ifaceName->ident + " 的签名不一致：接口为 " + wanted
                                 + "，此处为 " + actual);
            }
        }
    }

    // 构造函数按参数数量重载
    auto& arities = classCtorArities[name];
    for (auto& ctor : cls.ctors) {
        resolveParams(ctor->params.get());
        resolveDefaults(ctor->params.get(), "构造函数");
        const std::vector<TypeInfo> params = paramTypesOf(ctor->params.get());
        if (std::find(arities.begin(), arities.end(), params.size()) != arities.end()) {
            reportError(*ctor, "参数数量相同的构造函数重定义：" + name);
            continue;
        }
        arities.push_back(params.size());
        memberParamTypes[buildCtorName(name, params.size())] = params;
    }
}

// 解析函数签名并更新符号
void SemanticAnalyzer::resolveSignatures(Program& module)
{
    enterModule(module);
    for (auto& enumDecl : module.enums) {
        if (!enumDecl->hasPayload) continue;
        auto& tlayout = taggedEnumLayouts[enumDecl->name];
        for (size_t i = 0; i < enumDecl->variants.size() && i < tlayout.variants.size(); ++i) {
            for (size_t f = 0; f < enumDecl->variants[i].fields.size(); ++f) {
                auto& ftype = enumDecl->variants[i].fields[f].second;
                resolveType(*enumDecl, ftype);
                if (ftype.kind == SymbolKind::Enum && ftype.className == enumDecl->name) {
                    reportError(*enumDecl, "带负载的枚举不能按值包含自身：" + enumDecl->name + "（递归结构请使用 class）");
                }
                tlayout.variants[i].fields[f].second = ftype;
            }
        }
    }
    for (auto& ext : module.externFuncs) {
        resolveParams(ext->params.get());
        resolveDefaults(ext->params.get(), "外部函数");
        resolveType(*ext, ext->returnType);
        // vLang 的函数值是闭包对象，C 无法当函数指针调用：C 函数指针写作 extern "C" func(...)
        const std::string fix = "；C 函数指针写作 extern \"C\" func(...) -> R，要把闭包对象交给 C 则声明为 rawptr<void>，"
                                "在 unsafe 中传 rawptr<void>(f)";
        if (ext->params) {
            for (const auto& p : ext->params->params) {
                if (isFuncValueType(p->type)) {
                    reportError(*ext, "外部函数 " + ext->name->ident + " 的参数 " + p->ident + " 不能是 vLang 函数值 "
                                      + describeType(p->type) + fix);
                }
            }
        }
        if (isFuncValueType(ext->returnType)) {
            reportError(*ext, "外部函数 " + ext->name->ident + " 不能返回 vLang 函数值 " + describeType(ext->returnType) + fix);
        }
        if (SymbolInfo* symbol = currentScope->lookupLocal(ext->name->ident); symbol && symbol->isExtern) {
            symbol->paramTypes = paramTypesOf(ext->params.get());
            symbol->returnType = ext->returnType;
        }
    }
    for (auto& func : module.functions) {
        if (!func->typeParams.empty()) continue; // 泛型函数在实例化时解析
        resolveParams(func->params.get());
        resolveDefaults(func->params.get());
        resolveType(*func, func->returnType, true);
        if (SymbolInfo* symbol = currentScope->lookupLocal(func->name->ident); symbol && symbol->funcDef == func.get()) {
            symbol->paramTypes = paramTypesOf(func->params.get());
            symbol->returnType = func->returnType;
        }
        if (func->name->ident == "main" && (func->returnType.kind == SymbolKind::Class || isStringType(func->returnType))) {
            reportError(*func, "main 只能返回整数或 void");
        }
    }
}

// 编译期常量表达式求值
struct ConstEvalValue {
    enum class Kind { Int, Float, String } kind = Kind::Int;
    int64_t intVal = 0;
    double floatVal = 0.0;
    std::string strVal;
};

static bool tryEvalConstExpr(const Expr* expr, ConstEvalValue& out)
{
    if (!expr) return false;
    if (auto* lq = dynamic_cast<const LayoutQueryExpr*>(expr)) {
        out.kind = ConstEvalValue::Kind::Int;
        out.intVal = static_cast<int64_t>(lq->resolvedValue);
        return true;
    }
    if (auto* num = dynamic_cast<const NumberExpr*>(expr)) {
        out.kind = ConstEvalValue::Kind::Int;
        out.intVal = num->value;
        return true;
    }
    if (auto* fnum = dynamic_cast<const FloatNumberExpr*>(expr)) {
        out.kind = ConstEvalValue::Kind::Float;
        out.floatVal = fnum->value;
        return true;
    }
    if (auto* str = dynamic_cast<const StringLiteralExpr*>(expr)) {
        out.kind = ConstEvalValue::Kind::String;
        out.strVal = str->value;
        return true;
    }
    if (auto* ident = dynamic_cast<const IdentExpr*>(expr)) {
        const SymbolInfo* sym = ident->symbol;
        if (!sym || !sym->isConst || !sym->hasConstValue) return false;
        if (sym->kind == SymbolKind::String) {
            out.kind = ConstEvalValue::Kind::String;
            out.strVal = sym->constStrValue;
        } else if (sym->kind == SymbolKind::Float || sym->isFloat) {
            out.kind = ConstEvalValue::Kind::Float;
            out.floatVal = sym->constFloatValue;
        } else {
            out.kind = ConstEvalValue::Kind::Int;
            out.intVal = sym->constIntValue;
        }
        return true;
    }
    if (auto* member = dynamic_cast<const MemberAccessExpr*>(expr)) {
        const SymbolInfo* sym = member->symbol;
        if (!sym || !sym->isConst || !sym->hasConstValue) return false;
        if (sym->kind == SymbolKind::String) {
            out.kind = ConstEvalValue::Kind::String;
            out.strVal = sym->constStrValue;
        } else if (sym->kind == SymbolKind::Float || sym->isFloat) {
            out.kind = ConstEvalValue::Kind::Float;
            out.floatVal = sym->constFloatValue;
        } else {
            out.kind = ConstEvalValue::Kind::Int;
            out.intVal = sym->constIntValue;
        }
        return true;
    }
    if (auto* unary = dynamic_cast<const UnaryExpr*>(expr)) {
        ConstEvalValue v;
        if (!tryEvalConstExpr(unary->rhs.get(), v)) return false;
        if (v.kind == ConstEvalValue::Kind::Float) {
            if (unary->op == '+') { out = v; return true; }
            if (unary->op == '-') { out.kind = ConstEvalValue::Kind::Float; out.floatVal = -v.floatVal; return true; }
            return false;
        }
        if (v.kind == ConstEvalValue::Kind::Int) {
            out.kind = ConstEvalValue::Kind::Int;
            if (unary->op == '+') out.intVal = v.intVal;
            else if (unary->op == '-') out.intVal = -v.intVal;
            else if (unary->op == '~') out.intVal = ~v.intVal;
            else return false;
            return true;
        }
        return false;
    }
    if (auto* cast = dynamic_cast<const CastExpr*>(expr)) {
        ConstEvalValue v;
        if (!tryEvalConstExpr(cast->value.get(), v)) return false;
        if (cast->targetType.kind == SymbolKind::Float || cast->targetType.isFloat) {
            out.kind = ConstEvalValue::Kind::Float;
            out.floatVal = (v.kind == ConstEvalValue::Kind::Float) ? v.floatVal : static_cast<double>(v.intVal);
            if (cast->targetType.floatBits == 32) out.floatVal = static_cast<float>(out.floatVal);
            return true;
        }
        if (cast->targetType.kind == SymbolKind::Int) {
            out.kind = ConstEvalValue::Kind::Int;
            int64_t raw = (v.kind == ConstEvalValue::Kind::Float) ? static_cast<int64_t>(v.floatVal) : v.intVal;
            if (cast->targetType.intBits == 1) out.intVal = raw != 0 ? 1 : 0;
            else if (cast->targetType.intBits == 8) out.intVal = cast->targetType.isUnsigned ? static_cast<uint8_t>(raw) : static_cast<int8_t>(raw);
            else if (cast->targetType.intBits == 16) out.intVal = cast->targetType.isUnsigned ? static_cast<uint16_t>(raw) : static_cast<int16_t>(raw);
            else if (cast->targetType.intBits == 32) out.intVal = cast->targetType.isUnsigned ? static_cast<uint32_t>(raw) : static_cast<int32_t>(raw);
            else out.intVal = raw;
            return true;
        }
        return false;
    }
    if (auto* bin = dynamic_cast<const BinaryExpr*>(expr)) {
        ConstEvalValue l, r;
        if (!tryEvalConstExpr(bin->lhs.get(), l) || !tryEvalConstExpr(bin->rhs.get(), r)) return false;
        if (l.kind == ConstEvalValue::Kind::String && r.kind == ConstEvalValue::Kind::String && bin->op == '+') {
            out.kind = ConstEvalValue::Kind::String;
            out.strVal = l.strVal + r.strVal;
            return true;
        }
        if (l.kind == ConstEvalValue::Kind::Float || r.kind == ConstEvalValue::Kind::Float) {
            double lv = l.kind == ConstEvalValue::Kind::Float ? l.floatVal : static_cast<double>(l.intVal);
            double rv = r.kind == ConstEvalValue::Kind::Float ? r.floatVal : static_cast<double>(r.intVal);
            out.kind = ConstEvalValue::Kind::Float;
            if (bin->op == '+') out.floatVal = lv + rv;
            else if (bin->op == '-') out.floatVal = lv - rv;
            else if (bin->op == '*') out.floatVal = lv * rv;
            else if (bin->op == '/') { if (rv == 0.0) return false; out.floatVal = lv / rv; }
            else return false;
            return true;
        }
        if (l.kind == ConstEvalValue::Kind::Int && r.kind == ConstEvalValue::Kind::Int) {
            out.kind = ConstEvalValue::Kind::Int;
            switch (bin->op) {
            case '+': out.intVal = l.intVal + r.intVal; return true;
            case '-': out.intVal = l.intVal - r.intVal; return true;
            case '*': out.intVal = l.intVal * r.intVal; return true;
            case '/': if (r.intVal == 0) return false; out.intVal = l.intVal / r.intVal; return true;
            case '%': if (r.intVal == 0) return false; out.intVal = l.intVal % r.intVal; return true;
            case '&': out.intVal = l.intVal & r.intVal; return true;
            case '|': out.intVal = l.intVal | r.intVal; return true;
            case '^': out.intVal = l.intVal ^ r.intVal; return true;
            case 'l': out.intVal = l.intVal << (r.intVal & 63); return true;
            case 'r': out.intVal = l.intVal >> (r.intVal & 63); return true;
            default: return false;
            }
        }
        return false;
    }
    if (auto* b = dynamic_cast<const BoolExpr*>(expr)) {
        ConstEvalValue l;
        if (!tryEvalConstExpr(b->lhs.get(), l)) return false;
        if (b->symbol == "!") {
            out.kind = ConstEvalValue::Kind::Int;
            out.intVal = (l.kind == ConstEvalValue::Kind::Float ? l.floatVal == 0.0 : l.intVal == 0) ? 1 : 0;
            return true;
        }
        ConstEvalValue r;
        if (!tryEvalConstExpr(b->rhs.get(), r)) return false;
        out.kind = ConstEvalValue::Kind::Int;
        if (b->symbol == "&&") { out.intVal = (l.intVal != 0 && r.intVal != 0) ? 1 : 0; return true; }
        if (b->symbol == "||") { out.intVal = (l.intVal != 0 || r.intVal != 0) ? 1 : 0; return true; }
        if (l.kind == ConstEvalValue::Kind::Float || r.kind == ConstEvalValue::Kind::Float) {
            double lv = l.kind == ConstEvalValue::Kind::Float ? l.floatVal : static_cast<double>(l.intVal);
            double rv = r.kind == ConstEvalValue::Kind::Float ? r.floatVal : static_cast<double>(r.intVal);
            if (b->symbol == "==") out.intVal = lv == rv;
            else if (b->symbol == "!=") out.intVal = lv != rv;
            else if (b->symbol == "<") out.intVal = lv < rv;
            else if (b->symbol == "<=") out.intVal = lv <= rv;
            else if (b->symbol == ">") out.intVal = lv > rv;
            else if (b->symbol == ">=") out.intVal = lv >= rv;
            else return false;
            return true;
        }
        if (b->symbol == "==") out.intVal = l.intVal == r.intVal;
        else if (b->symbol == "!=") out.intVal = l.intVal != r.intVal;
        else if (b->symbol == "<") out.intVal = l.intVal < r.intVal;
        else if (b->symbol == "<=") out.intVal = l.intVal <= r.intVal;
        else if (b->symbol == ">") out.intVal = l.intVal > r.intVal;
        else if (b->symbol == ">=") out.intVal = l.intVal >= r.intVal;
        else return false;
        return true;
    }
    return false;
}

// 字符串常量只能用字符串初始化，数值常量只能用数值初始化
static bool constValueFits(const TypeInfo& type, const ConstEvalValue& val)
{
    return (type.kind == SymbolKind::String) == (val.kind == ConstEvalValue::Kind::String);
}

static bool hasExplicitF32(const Expr* expr)
{
    if (!expr) return false;
    if (auto* ref = dynamic_cast<const ExprRef*>(expr)) return hasExplicitF32(ref->target);
    if (dynamic_cast<const FloatNumberExpr*>(expr) || dynamic_cast<const NumberExpr*>(expr)) return false;
    if (auto* u = dynamic_cast<const UnaryExpr*>(expr)) {
        if (!u->overload) return hasExplicitF32(u->rhs.get());
    }
    if (auto* b = dynamic_cast<const BinaryExpr*>(expr)) {
        if (!b->overload) return hasExplicitF32(b->lhs.get()) || hasExplicitF32(b->rhs.get());
    }
    const TypeInfo t = evaluateExprType(expr);
    return (t.kind == SymbolKind::Float || t.isFloat) && t.pointerLevel == 0 && t.floatBits == 32;
}

// 默认值复制成调用处的字面量：字面量照抄，const 常量取它的值（常量的值在分析其模块时才求出）
static std::unique_ptr<Expr> defaultLiteral(const Expr* value, const ASTNode& at)
{
    std::unique_ptr<Expr> literal = copyLiteral(value, at);
    if (literal) return literal;
    ConstEvalValue v;
    if (!tryEvalConstExpr(value, v)) return nullptr;
    if (v.kind == ConstEvalValue::Kind::String) literal = std::make_unique<StringLiteralExpr>(v.strVal);
    else if (v.kind == ConstEvalValue::Kind::Float) literal = std::make_unique<FloatNumberExpr>(v.floatVal);
    else {
        const TypeInfo type = evaluateExprType(value);
        const int bits = type.kind == SymbolKind::Int && (type.intBits == 1 || type.intBits == 8) ? type.intBits : 0;
        literal = std::make_unique<NumberExpr>(v.intVal, bits);
    }
    literal->fileId = at.fileId;
    literal->lineno = at.lineno;
    literal->column = at.column;
    literal->endLine = at.endLine;
    literal->endColumn = at.endColumn;
    return literal;
}

// 默认值是否为编译期常量：字面量（可带负号）、nil，或 const 常量（不含枚举值）
static bool isConstDefault(const Expr* value)
{
    if (dynamic_cast<const NumberExpr*>(value) || dynamic_cast<const FloatNumberExpr*>(value)
        || dynamic_cast<const StringLiteralExpr*>(value) || dynamic_cast<const NilExpr*>(value)) return true;
    if (auto* u = dynamic_cast<const UnaryExpr*>(value)) {
        return u->op == '-' && !u->overload
            && (dynamic_cast<const NumberExpr*>(u->rhs.get()) || dynamic_cast<const FloatNumberExpr*>(u->rhs.get()));
    }
    const SymbolInfo* sym = nullptr;
    if (auto* id = dynamic_cast<const IdentExpr*>(value)) sym = id->symbol;
    else if (auto* m = dynamic_cast<const MemberAccessExpr*>(value)) sym = m->symbol;
    return sym && sym->isConst && sym->kind != SymbolKind::Enum;
}

void SemanticAnalyzer::resolveDefaults(const ParamList* cparams, const char* forbidden)
{
    if (!cparams || cparams->defaults.empty()) return;
    auto* params = const_cast<ParamList*>(cparams);
    const Expr* lastDefault = nullptr;
    const size_t n = params->params.size();
    for (size_t i = 0; i < n; ++i) {
        const IdentExpr& param = *params->params[i];
        std::unique_ptr<Expr>* slot = i < params->defaults.size() ? &params->defaults[i] : nullptr;
        if (!slot || !*slot) {
            // 有默认值的参数之后只能再有最后一个函数参数（由尾随闭包给出）
            const bool closure = i + 1 == n && (isFuncValueType(param.type) || isCFuncType(param.type));
            if (lastDefault && !closure) {
                reportError(*lastDefault, "参数 " + param.ident + " 没有默认值，不能写在有默认值的参数之后"
                                          "（只有最后一个函数参数可以，由尾随闭包给出）");
            }
            continue;
        }
        Expr& value = **slot;
        lastDefault = &value;
        if (forbidden) {
            reportError(value, std::string(forbidden) + "的参数不能有默认值");
            continue;
        }
        analyzeExpr(value);
        if (!isConstDefault(&value)) {
            reportError(value, "参数 " + param.ident + " 的默认值必须是编译期常量：数字、字符串、true / false、nil 或 const 常量");
            continue;
        }
        expectType(value, param.type, &value);
        if (auto literal = defaultLiteral(&value, value)) *slot = std::move(literal);
    }
}

static std::string bestSuggestion(const std::string& target, const std::vector<std::string>& candidates);

bool SemanticAnalyzer::isNamedCall(StructInitExpr& init)
{
    if (!init.typeArgs.empty() || init.fields.empty()) return false;
    auto isTypeName = [&](SymbolInfo* sym) {
        return sym->kind == SymbolKind::Program
            || (classSymbols.count(sym->className) && classSymbols[sym->className] == sym)
            || (enumSymbols.count(sym->className) && enumSymbols[sym->className] == sym);
    };
    if (!init.target) {
        SymbolInfo* sym = currentScope->lookup(init.name);
        return sym && sym->kind == SymbolKind::Function;
    }
    if (SymbolInfo* member = moduleMember(init.target.get(), init.name)) return member->kind == SymbolKind::Function;
    if (auto* id = dynamic_cast<IdentExpr*>(init.target.get())) {
        // 未知的名字（多半是模块）交给 struct 构造报错
        SymbolInfo* sym = currentScope->lookup(id->ident);
        return sym && sym->kind != SymbolKind::Function && !isTypeName(sym);
    }
    if (auto* inner = dynamic_cast<MemberAccessExpr*>(init.target.get())) {
        if (SymbolInfo* sym = moduleMember(inner->target.get(), inner->member->ident)) return !isTypeName(sym);
    }
    return true;
}

bool SemanticAnalyzer::normalizeCall(const ASTNode& node, std::unique_ptr<ArgList>& args, const ParamList* params,
                                     const std::string& name)
{
    const bool named = args && !args->names.empty();
    const bool defaults = params && !params->defaults.empty();
    const bool trailingClosure = args && args->trailing;
    if (!named && !defaults && !(trailingClosure && params)) {
        if (args) args->trailing = false;
        return true;
    }
    if (!params) {
        reportError(node, name + " 不接受具名实参");
        return false;
    }
    const size_t n = params->params.size();
    std::vector<std::unique_ptr<Expr>> slots(n);
    std::vector<std::unique_ptr<Expr>> extra; // 出错时仍要分析的多余实参
    std::unique_ptr<Expr> trailing;
    size_t count = args ? args->args.size() : 0;
    if (args && args->trailing && count > 0) trailing = std::move(args->args[--count]);
    bool ok = true;
    size_t positional = 0;
    int lastNamed = -1;
    for (size_t i = 0; i < count; ++i) {
        const std::string label = named ? args->names[i] : "";
        size_t index = 0;
        if (label.empty()) {
            index = positional++;
            if (index >= n) {
                reportError(node, "函数调用参数数量不匹配：" + name + " 只有 " + std::to_string(n) + " 个参数");
                ok = false;
                extra.push_back(std::move(args->args[i]));
                continue;
            }
        } else {
            auto it = std::find_if(params->params.begin(), params->params.end(),
                                   [&](const auto& p) { return p->ident == label; });
            if (it == params->params.end()) {
                std::vector<std::string> names;
                for (const auto& p : params->params) names.push_back(p->ident);
                const std::string sug = bestSuggestion(label, names);
                reportError(*args->args[i], name + " 没有名为 " + label + " 的参数"
                                            + (sug.empty() ? "" : "（您是否想写 '" + sug + "'？）"));
                ok = false;
                extra.push_back(std::move(args->args[i]));
                continue;
            }
            index = static_cast<size_t>(it - params->params.begin());
            if (slots[index]) {
                reportError(*args->args[i], "参数 " + label + " 已经按位置给出");
                ok = false;
                extra.push_back(std::move(args->args[i]));
                continue;
            }
            if (static_cast<int>(index) < lastNamed) {
                reportError(*args->args[i], "具名实参要按参数的声明顺序书写：" + label + " 应写在 "
                                            + params->params[lastNamed]->ident + " 之前");
                ok = false;
            }
            lastNamed = static_cast<int>(index);
        }
        slots[index] = std::move(args->args[i]);
    }
    if (trailing) {
        if (n == 0 || slots[n - 1]) {
            reportError(*trailing, n == 0 ? name + " 没有参数，不能接尾随闭包"
                                          : "尾随闭包对应最后一个参数 " + params->params[n - 1]->ident + "，它已经给出");
            ok = false;
            extra.push_back(std::move(trailing));
        } else {
            slots[n - 1] = std::move(trailing);
        }
    }
    for (size_t i = 0; i < n; ++i) {
        if (slots[i]) continue;
        const Expr* def = i < params->defaults.size() ? params->defaults[i].get() : nullptr;
        if (def) slots[i] = defaultLiteral(def, node);
        if (def && !slots[i]) {
            reportError(node, "参数 " + params->params[i]->ident + " 的默认值在这里还不能求值");
            ok = false;
        } else if (!def) {
            reportError(node, "调用 " + name + " 缺少参数 " + params->params[i]->ident);
            ok = false;
        }
    }
    if (!args) args = std::make_unique<ArgList>(std::vector<std::unique_ptr<Expr>>());
    args->args.clear();
    for (auto& slot : slots) if (slot || ok) args->args.push_back(std::move(slot));
    if (!ok) {
        // 已报错：剩下的实参照常分析，以便报告其中的错误
        for (auto& e : extra) args->args.push_back(std::move(e));
        args->args.erase(std::remove(args->args.begin(), args->args.end(), nullptr), args->args.end());
        for (auto& e : args->args) analyzeExpr(*e);
        args->args.clear();
    }
    args->names.clear();
    args->trailing = false;
    return ok;
}

static void checkConstShift(const ASTNode& rhsNode, const TypeInfo& lhsType, const Expr* rhsExpr)
{
    if (lhsType.pointerLevel != 0) return;
    if (lhsType.kind != SymbolKind::Int && lhsType.kind != SymbolKind::Enum) return;
    ConstEvalValue shift;
    if (!tryEvalConstExpr(rhsExpr, shift) || shift.kind != ConstEvalValue::Kind::Int) return;
    const int bitWidth = std::max(32, lhsType.intBits);
    if (shift.intVal < 0 || shift.intVal >= bitWidth) {
        reportWarningAt(rhsNode, "语义分析",
                        "移位数 " + std::to_string(shift.intVal) + " 超出类型位宽（0.."
                            + std::to_string(bitWidth - 1) + "），将按 " + std::to_string(bitWidth) + " 取模");
    }
}

static void storeConstValue(SymbolInfo& sym, const TypeInfo& type, const ConstEvalValue& val)
{
    sym.hasConstValue = true;
    if (type.kind == SymbolKind::String) {
        sym.constStrValue = val.strVal;
    } else if (type.kind == SymbolKind::Float || type.isFloat) {
        double v = (val.kind == ConstEvalValue::Kind::Float) ? val.floatVal : static_cast<double>(val.intVal);
        sym.constFloatValue = type.floatBits == 32 ? static_cast<float>(v) : v;
    } else {
        sym.constIntValue = (val.kind == ConstEvalValue::Kind::Float) ? static_cast<int64_t>(val.floatVal) : val.intVal;
    }
}

void SemanticAnalyzer::analyzeModule(Program& module)
{
    enterModule(module);
    for (auto& cd : module.constDecls) {
        TypeInfo& type = cd->name->type;
        if (!type.isInferred) resolveType(*cd, type);
        if (cd->expr) {
            analyzeExpr(*cd->expr);
            if (type.isInferred) {
                TypeInfo inferred = evaluateExprType(cd->expr.get());
                if (inferred.kind != SymbolKind::Invalid) {
                    type = inferred;
                    if ((type.kind == SymbolKind::Float || type.isFloat) && type.pointerLevel == 0
                        && !hasExplicitF32(cd->expr.get())) {
                        type.floatBits = 64;
                    }
                }
                type.isInferred = false;
                type.isConst = true;
            }
            expectType(*cd, type, cd->expr.get());
            ConstEvalValue cval;
            if (!tryEvalConstExpr(cd->expr.get(), cval)) {
                reportError(*cd, "const 常量必须使用编译期常量表达式初始化：" + cd->name->ident);
            } else if (!constValueFits(type, cval)) {
                reportError(*cd, "const 常量的初值类型不匹配：" + cd->name->ident);
            } else if (SymbolInfo* sym = currentScope->lookupLocal(cd->name->ident)) {
                sym->kind = type.kind;
                sym->pointerLevel = type.pointerLevel;
                sym->isFloat = type.isFloat;
                sym->intBits = type.intBits;
                sym->isUnsigned = type.isUnsigned;
                sym->floatBits = type.floatBits;
                sym->className = type.className;
                sym->isConst = true;
                storeConstValue(*sym, type, cval);
            }
        } else {
            reportError(*cd, "const 常量声明必须初始化：" + cd->name->ident);
        }
    }
    for (auto& cls : module.classes) {
        auto known = classDecls.find(cls->name->ident);
        if (known != classDecls.end() && known->second == cls.get()) analyzeClass(*cls);
    }
    for (auto& func : module.functions) {
        checkDispatch(*func, true);
        if (func->typeParams.empty()) analyzeFunc(*func);
    }
}

const std::vector<TypeInfo>* SemanticAnalyzer::findCtor(const std::string& className, size_t paramCount) const
{
    const std::string owner = ctorOwner(className, paramCount);
    return owner.empty() ? nullptr : &memberParamTypes[buildCtorName(owner, paramCount)];
}

// 按值内嵌的类字段不能形成环，否则对象大小无限
void SemanticAnalyzer::checkClassLayouts(const std::vector<ClassDecl*>& classes)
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
    for (auto* cls : classes) {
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
    if (SymbolInfo* existing = currentScope->lookupLocal(name)) {
        reportError(node, "变量重定义：" + name);
        if (existing->declLine > 0) {
            reportNoteAt(existing->declFileId, existing->declLine, existing->declCol,
                         existing->declLine, existing->declEndCol, "'" + name + "' 先前声明在此");
        }
        return;
    }
    SymbolInfo info{ name, type };
    info.declFileId = node.fileId;
    info.declLine = node.lineno;
    info.declCol = node.column;
    info.declEndCol = node.endColumn > 0 ? node.endColumn : node.column;
    declareSymbol(name, info);
    recordLocalDecl(name);
}

void SemanticAnalyzer::recordLocalDecl(const std::string& name)
{
    if (captureFrames.empty()) return; // 全局变量
    if (SymbolInfo* symbol = currentScope->lookupLocal(name)) localDecls[symbol] = { useLoopDepth, captureFrames.size() };
}

// 一次引用可以移走变量，需要同时满足：
// - 它是源码里对这个变量的最后一次引用，而且和声明在同一层函数、同一层循环里：
//   执行到它之后，控制流只会往后走，后面不再有人读这个变量；
// - 它所在的语句，以及包住它的语句（if 条件、match 的对象、for-in 的容器）里没有别的引用：
//   求值顺序不影响结果，也没有借用自这个变量、活得比这次引用更久的值；
// - 变量没有被取地址，也没有被嵌套函数、匿名函数或 spawn 捕获。
// 代码生成还要再看一遍：交出所有权的位置、类型不需要转换、作用域里没有 defer
void SemanticAnalyzer::markLastUses()
{
    for (auto& [symbol, uses] : localUses) {
        auto decl = localDecls.find(symbol);
        if (decl == localDecls.end() || uses.empty()) continue;
        if (symbol->escapes || capturedFrom.count(symbol)) continue;
        const VarUse& last = uses.back();
        if (last.loopDepth != decl->second.loopDepth || last.frameDepth != decl->second.frameDepth) continue;
        bool shared = false;
        for (size_t i = 0; i + 1 < uses.size() && !shared; ++i) {
            const int stmt = uses[i].openStmts.empty() ? -1 : uses[i].openStmts.back();
            shared = uses[i].ident == last.ident
                || std::find(last.openStmts.begin(), last.openStmts.end(), stmt) != last.openStmts.end();
        }
        if (!shared) last.ident->lastUse = true;
    }
}

void SemanticAnalyzer::declareParams(const ParamList* params)
{
    if (!params) return;
    for (const auto& param : params->params) declareVariable(*param, param->ident, param->type);
}

// 一段语句是否在每条路径上都不会执行到末尾：以 return 结束、调用 os.exit、
// 两个分支都如此的 if/else、每个分支都如此的 match 与 select、没有 break 的 while (true)
static bool alwaysExits(const StmtList* list);

static bool containsBreak(const StmtList* list)
{
    if (!list) return false;
    for (const auto& stmt : list->stmts) {
        const Stmt* s = stmt.get();
        if (dynamic_cast<const BreakStmt*>(s)) return true;
        // 内层循环里的 break 属于内层循环；嵌套函数、spawn 里不能 break 外层
        if (auto* i = dynamic_cast<const IfStmt*>(s)) {
            if (containsBreak(i->if_body.get()) || containsBreak(i->else_body.get())) return true;
        } else if (auto* u = dynamic_cast<const UnsafeStmt*>(s)) {
            if (containsBreak(u->body.get())) return true;
        } else if (auto* m = dynamic_cast<const MatchStmt*>(s)) {
            for (const auto& arm : m->arms) if (containsBreak(arm.body.get())) return true;
        } else if (auto* sel = dynamic_cast<const SelectStmt*>(s)) {
            for (const auto& c : sel->cases) if (containsBreak(c->body.get())) return true;
        }
    }
    return false;
}

static bool stmtAlwaysExits(const Stmt* s)
{
    if (dynamic_cast<const ReturnStmt*>(s)) return true;
    if (auto* e = dynamic_cast<const ExprStmt*>(s)) {
        auto* call = dynamic_cast<const MethodCallExpr*>(e->expr.get());
        auto* target = call ? dynamic_cast<const IdentExpr*>(call->target.get()) : nullptr;
        return call && target && call->function && call->method->ident == "exit" && target->ident == "os";
    }
    if (auto* i = dynamic_cast<const IfStmt*>(s)) {
        return i->else_body && alwaysExits(i->if_body.get()) && alwaysExits(i->else_body.get());
    }
    if (auto* u = dynamic_cast<const UnsafeStmt*>(s)) return alwaysExits(u->body.get());
    if (auto* m = dynamic_cast<const MatchStmt*>(s)) {
        // 分支是否覆盖所有情况由 match 的检查负责（整数与字符串必须有 default，枚举必须穷尽或有 default）
        if (m->arms.empty()) return false;
        for (const auto& arm : m->arms) if (!alwaysExits(arm.body.get())) return false;
        return true;
    }
    if (auto* sel = dynamic_cast<const SelectStmt*>(s)) {
        if (sel->cases.empty()) return false;
        for (const auto& c : sel->cases) if (!alwaysExits(c->body.get())) return false;
        return true;
    }
    if (auto* w = dynamic_cast<const WhileStmt*>(s)) {
        ConstEvalValue cond;
        return w->condition && tryEvalConstExpr(w->condition.get(), cond) && cond.kind == ConstEvalValue::Kind::Int
            && cond.intVal != 0 && !containsBreak(w->loop_body.get());
    }
    return false;
}

static bool alwaysExits(const StmtList* list)
{
    if (!list) return false;
    for (const auto& stmt : list->stmts) {
        if (stmtAlwaysExits(stmt.get())) return true;
    }
    return false;
}

// 有返回值的函数不能执行到末尾
static bool needsReturnCheck(const TypeInfo& type)
{
    return !type.isVoid && type.kind != SymbolKind::Invalid;
}

void SemanticAnalyzer::analyzeBody(Scope*& bodyScope, std::vector<SymbolInfo*>& captures, bool shared,
                                   const ParamList* params, const StmtList* body, ReturnKind kind, const TypeInfo& type,
                                   const ASTNode* owner)
{
    bodyScope = enterScope();
    const bool outerAsync = std::exchange(inAsync, std::exchange(nextBodyAsync, false));
    const bool parallel = std::exchange(parallelPending, false);
    if (parallel) parallelFrames.push_back({ bodyScope, owner, {} });
    captureFrames.push_back({ currentScope, &captures, shared });
    const int outerLoopDepth = std::exchange(loopDepth, 0);
    const ReturnKind outerReturnKind = std::exchange(returnKind, kind);
    const TypeInfo outerReturnType = std::exchange(returnType, type);
    declareParams(params);
    analyzeStmts(body);
    if (kind == ReturnKind::Value && body && needsReturnCheck(type) && !alwaysExits(body)) {
        reportMissingReturn(owner ? *owner : static_cast<const ASTNode&>(*body), body, type);
    }
    returnType = outerReturnType;
    returnKind = outerReturnKind;
    loopDepth = outerLoopDepth;
    inAsync = outerAsync;
    captureFrames.pop_back();
    if (parallel) {
        finishParallel(parallelFrames.back());
        parallelFrames.pop_back();
    }
    exitScope();
}

// 指向函数体的最后一条语句；函数体为空时指向函数本身
void SemanticAnalyzer::reportMissingReturn(const ASTNode& owner, const StmtList* body, const TypeInfo& type)
{
    const ASTNode* at = body->stmts.empty() ? &owner : body->stmts.back().get();
    reportError(*at, "函数返回 " + describeType(type) + "，但可能执行到末尾而没有 return；请在每条路径的最后写 return");
}

void SemanticAnalyzer::analyzeFunc(Func& func)
{
    func.scope = currentScope;
    auto outerFeatures = std::exchange(funcFeatures, func.targetFeatures);
    auto outerGuards = std::exchange(guardFeatures, {});
    checkTargetFeatures(func);
    if (func.isAsync) {
        resolveType(func, func.asyncResult, true);
        if (isTupleType(func.asyncResult)) reportError(func, "async 函数只能返回一个值");
        nextBodyAsync = true;
    }
    analyzeBody(func.body_scope, func.captures, true, func.params.get(), func.stmts.get(), ReturnKind::Value,
                func.isAsync ? func.asyncResult : func.returnType,
                func.lineno > 0 ? static_cast<const ASTNode*>(&func) : func.name.get());
    if (func.isAsync) markAsyncParams(func.body_scope, func.params.get());
    funcFeatures = std::move(outerFeatures);
    guardFeatures = std::move(outerGuards);
}

// ===== @target_feature 与 cpu.has =====

std::set<std::string> SemanticAnalyzer::availableFeatures() const
{
    std::vector<std::string> names(funcFeatures.begin(), funcFeatures.end());
    for (const auto& g : guardFeatures) names.insert(names.end(), g.begin(), g.end());
    return cpuFeatureClosure(names);
}

// simd<T> 只能出现在真正按这些扩展编译的函数里（cpu.has 的保护不改变函数本身的编译方式）
bool SemanticAnalyzer::scalableAllowed() const
{
    return cpuFeaturesAllowScalable(cpuFeatureClosure(funcFeatures));
}

// @dispatch：函数体按不带扩展的规则检查（每一份都要能编译），这里只决定另编哪几份
void SemanticAnalyzer::checkDispatch(Func& func, bool topLevel)
{
    if (func.dispatchFeatures.empty()) return;
    const ASTNode& where = func.lineno > 0 ? static_cast<const ASTNode&>(func) : static_cast<const ASTNode&>(*func.name);
    if (!topLevel) { reportError(where, "@dispatch 只能用于顶层函数"); return; }
    if (!func.typeParams.empty()) { reportError(where, "@dispatch 不能用于泛型函数"); return; }
    if (!func.targetFeatures.empty()) {
        reportError(where, "@dispatch 与 @target_feature 不能同时使用：@dispatch 的每一份已经按各自的扩展编译");
        return;
    }
    if (func.isExportC || !func.linkName.empty()) { reportError(where, "@dispatch 不能用于 export 或 @link_name 函数"); return; }
    const std::string arch = getComptimeValue("arch");
    const std::set<std::string> base = cpuFeatureClosure({});
    func.dispatchVariants.clear();
    for (const auto& name : func.dispatchFeatures) {
        const CpuFeature* f = findCpuFeature(name);
        if (!f) { reportError(where, "@dispatch：未知的 CPU 扩展 \"" + name + "\""); continue; }
        // 别的架构的扩展留给那个架构；目标架构总有的（AArch64 的 neon）就是不带扩展的那一份
        if (f->arch != arch || base.count(name)) continue;
        if (std::find(func.dispatchVariants.begin(), func.dispatchVariants.end(), name) == func.dispatchVariants.end()) {
            func.dispatchVariants.push_back(name);
        }
    }
}

void SemanticAnalyzer::checkTargetFeatures(Func& func)
{
    const ASTNode& at = func.lineno > 0 ? static_cast<const ASTNode&>(func) : static_cast<const ASTNode&>(*func.name);
    for (const auto& name : func.targetFeatures) {
        if (const std::string why = cpuFeatureProblem(name); !why.empty()) reportError(at, "@target_feature：" + why);
    }
    if (scalableAllowed()) return;
    const auto bad = [&](const TypeInfo& t) { return containsScalableSimd(t); };
    bool uses = bad(func.returnType);
    if (func.params) for (const auto& p : func.params->params) uses = uses || bad(p->type);
    if (uses) {
        const std::string arch = getComptimeValue("arch");
        const std::string need = arch == "riscv64" ? "@target_feature(\"v\")" : arch == "aarch64" ? "@target_feature(\"sve\")" : "";
        reportError(at, "参数或返回值用到 simd<T> 的函数需要可伸缩向量扩展" + (need.empty() ? "，" + arch + " 没有这种扩展" : "：请加上 " + need));
    }
}

void SemanticAnalyzer::checkFeatureCall(const ASTNode& node, const Func& callee, const std::string& name)
{
    if (!callee.targetFeatures.empty() && unsafeDepth == 0) {
        const std::set<std::string> have = availableFeatures();
        for (const auto& need : cpuFeatureClosure(callee.targetFeatures)) {
            if (have.count(need)) continue;
            reportError(node, "调用 " + name + " 需要 CPU 支持 " + need + "：请放进 if (cpu.has(\"" + need
                              + "\")) { ... }，或在同样标了 @target_feature(\"" + need + "\") 的函数里调用");
            break;
        }
    }
    bool scalable = containsScalableSimd(callee.returnType);
    if (callee.params) for (const auto& p : callee.params->params) scalable = scalable || containsScalableSimd(p->type);
    if (scalable && !scalableAllowed()) {
        reportError(node, name + " 的参数或返回值是 simd<T>，只能在同样标了可伸缩向量扩展的函数里调用");
    }
}

// if 条件里的 cpu.has("x")（可以用 && 连接）：then 分支里可以用这些扩展
std::set<std::string> SemanticAnalyzer::guardedFeatures(const BoolExpr& condition) const
{
    std::set<std::string> out;
    if (condition.symbol == "&&") {
        if (condition.bool_lhs) out = guardedFeatures(*condition.bool_lhs);
        if (condition.bool_rhs) for (const auto& f : guardedFeatures(*condition.bool_rhs)) out.insert(f);
        return out;
    }
    auto* zero = dynamic_cast<const NumberExpr*>(condition.rhs.get());
    auto* call = dynamic_cast<const MethodCallExpr*>(condition.lhs.get());
    if (condition.symbol != "!=" || !zero || zero->value != 0 || !call || !call->function) return out;
    if (call->function->llvmName != "vlang_cpu_has" || !call->args || call->args->args.size() != 1) return out;
    if (auto* id = dynamic_cast<const NumberExpr*>(call->args->args[0].get())) {
        if (const CpuFeature* f = findCpuFeatureById(static_cast<int>(id->value))) out.insert(f->name);
    }
    return out;
}

// cpu.has("v")：参数必须是写在这里的字符串，换成运行时的扩展编号
void SemanticAnalyzer::analyzeCpuHas(MethodCallExpr& call)
{
    if (!call.args || call.args->args.size() != 1) return;
    auto* lit = dynamic_cast<StringLiteralExpr*>(call.args->args[0].get());
    if (!lit) {
        reportError(call, "cpu.has(...) 的参数必须直接写扩展名，例如 cpu.has(\"v\")");
        return;
    }
    if (const std::string why = cpuFeatureProblem(lit->value); !why.empty()) {
        reportError(*lit, "cpu.has：" + why);
        return;
    }
    auto number = std::make_unique<NumberExpr>(findCpuFeature(lit->value)->id);
    number->lineno = lit->lineno;
    number->column = lit->column;
    number->fileId = lit->fileId;
    call.args->args[0] = std::move(number);
}

void SemanticAnalyzer::analyzeSpawn(SpawnStmt& spawn)
{
    if (evalComptimeFlag("freestanding")) {
        reportError(spawn, "--freestanding 模式下不可使用 spawn（无线程运行时）");
    } else if (evalComptimeFlag("no_alloc")) {
        reportError(spawn, "--no-alloc 模式下禁止使用 spawn");
    }
    auto outerFeatures = std::exchange(funcFeatures, {});
    auto outerGuards = std::exchange(guardFeatures, {});
    analyzeBody(spawn.bodyScope, spawn.captures, false, nullptr, spawn.body.get(), ReturnKind::Plain, voidType);
    funcFeatures = std::move(outerFeatures);
    guardFeatures = std::move(outerGuards);
    for (const SymbolInfo* capture : spawn.captures) {
        if (containsScalableSimd(typeInfoFromSymbol(capture))) {
            reportError(spawn, "spawn 不能捕获 " + capture->name + "：simd<T> 没有编译期大小");
        }
    }
    // 捕获的变量会被多个线程同时访问：只允许不可变的值，或由锁、原子量保护的对象。unsafe 中不检查
    if (unsafeDepth > 0) return;
    for (const SymbolInfo* capture : spawn.captures) {
        std::string why;
        const TypeInfo captureType = typeInfoFromSymbol(capture);
        if (!isShareable(captureType, why)) {
            reportError(spawn, "spawn 不能捕获 " + capture->name + "（" + describeType(captureType) + "）：" + why);
        }
    }
}

// 能否在线程之间共享：值会被复制，引用指向的对象不能被无保护地修改。
// why 给出第一个原因，用于错误信息
bool SemanticAnalyzer::isShareable(const TypeInfo& type, std::string& why)
{
    const std::string name = describeType(type);
    if (isSyncType(type)) return true;
    // 实现 Executor 的类都检查过可以共享（analyze 的末尾），所以接口值也可以
    if (type.kind == SymbolKind::Class && type.className == "Executor" && interfaceMethods.count("Executor")) return true;
    if (isSimdType(type)) return true;  // 按值存放的数
    if (isStringType(type)) return true; // 字符串不可变
    if (isFuncValueType(type)) {
        why = "函数值可能捕获可变状态；请把需要的值直接写在 spawn 块里";
        return false;
    }
    if (isSpanType(type)) {
        why = "span 借用的存储在其他线程中可能失效";
        return false;
    }
    if (isRawPtrType(type) || type.kind == SymbolKind::Pointer) {
        why = "裸指针无法检查；确实需要时写在 unsafe { } 里";
        return false;
    }
    if (type.kind == SymbolKind::Channel && type.pointerLevel == 0) {
        // 经 channel 发送的值视为移交给接收方（发送后不应再修改），因此元素不必可共享；
        // 只有借用（span）和裸指针不能跨线程移交，而它们本来就不能作为 channel 的元素
        return true;
    }
    if (isContainerType(type)) {
        why = name + " 可以被修改；请改用 channel 传递数据，或放进 mutex<" + name + ">";
        return false;
    }
    if (type.kind == SymbolKind::Weak) {
        return type.typeParams.empty() || isShareable(type.typeParams[0], why);
    }
    if (type.kind == SymbolKind::Array && type.pointerLevel == 0) return isShareable(arrayElemType(type), why);
    if (isTupleType(type)) {
        for (const auto& part : type.typeParams) if (!isShareable(part, why)) return false;
        return true;
    }
    if (isTaggedEnumType(type)) {
        for (const auto& v : taggedEnumLayouts[type.className].variants) {
            for (const auto& [fn, ft] : v.fields) {
                (void)fn;
                if (!isShareable(ft, why)) return false;
            }
        }
        return true;
    }
    if (type.kind == SymbolKind::Class && type.pointerLevel == 0) {
        // struct、union 按值复制：每个字段可共享即可
        auto it = classSymbols.find(type.className);
        if (it == classSymbols.end()) return true;
        for (const auto& [fieldName, fieldType] : it->second->classFields) {
            if (!isShareable(fieldType, why)) {
                why = "字段 " + fieldName + "：" + why;
                return false;
            }
        }
        return true;
    }
    if (isObjectRefType(type)) return isShareableClass(type.className, why);
    return true; // 整数、浮点数、bool、枚举
}

// class 对象由多个线程共享：它和它的所有子类的字段都必须是 readonly 且可共享
// （可变状态放进 readonly 的 mutex<T> / atomic<T> 字段）
bool SemanticAnalyzer::isShareableClass(const std::string& className, std::string& why)
{
    if (auto it = shareableClasses.find(className); it != shareableClasses.end()) {
        if (!it->second.first) why = it->second.second;
        return it->second.first;
    }
    shareableClasses[className] = { true, "" }; // 递归引用自身时先假定可共享
    bool ok = true;
    std::string reason;
    if (auto it = classSymbols.find(className); it != classSymbols.end()) {
        for (const auto& [fieldName, fieldType] : it->second->classFields) {
            std::string owner = className;
            const FieldDecl* decl = findFieldDecl(className, fieldName, &owner);
            if (decl && !decl->isReadonly) {
                reason = owner + "." + fieldName + " 不是 readonly；多个线程共享的对象只能有 readonly 字段，"
                         "可变状态请放进 readonly 的 mutex<T> 或 atomic<T> 字段";
                ok = false;
                break;
            }
            std::string inner;
            if (!isShareable(fieldType, inner)) {
                reason = owner + "." + fieldName + "：" + inner;
                ok = false;
                break;
            }
        }
    }
    if (ok) {
        // 引用可能指向子类对象
        for (const auto& [child, base] : classBases) {
            if (base != className) continue;
            std::string inner;
            if (!isShareableClass(child, inner)) {
                reason = "子类 " + inner;
                ok = false;
                break;
            }
        }
    }
    shareableClasses[className] = { ok, reason };
    if (!ok) why = reason;
    return ok;
}

bool SemanticAnalyzer::containsMutableContainer(const TypeInfo& type, std::string& found)
{
    if (isSyncType(type) || (type.kind == SymbolKind::Channel && type.pointerLevel == 0)) return false;
    if (type.pointerLevel == 0
        && (type.kind == SymbolKind::Vector || type.kind == SymbolKind::Map
            || type.kind == SymbolKind::Deque || type.kind == SymbolKind::Queue)) {
        found = describeType(type);
        return true;
    }
    if (type.kind == SymbolKind::Array && type.pointerLevel == 0) {
        return containsMutableContainer(arrayElemType(type), found);
    }
    if (isTupleType(type)) {
        for (const auto& part : type.typeParams) {
            if (containsMutableContainer(part, found)) return true;
        }
        return false;
    }
    if (isTaggedEnumType(type)) {
        for (const auto& v : taggedEnumLayouts[type.className].variants) {
            for (const auto& [fn, ft] : v.fields) {
                (void)fn;
                if (containsMutableContainer(ft, found)) return true;
            }
        }
        return false;
    }
    if (type.kind == SymbolKind::Class && type.pointerLevel == 0) {
        auto it = classSymbols.find(type.className);
        if (it == classSymbols.end()) return false;
        for (const auto& [fieldName, fieldType] : it->second->classFields) {
            (void)fieldName;
            if (containsMutableContainer(fieldType, found)) return true;
        }
    }
    return false;
}

void SemanticAnalyzer::analyzeJob(JobExpr& job)
{
    if (evalComptimeFlag("freestanding")) {
        reportError(job, "--freestanding 模式下不可使用 job（无线程运行时）");
    }
    auto outerFeatures = std::exchange(funcFeatures, {});
    auto outerGuards = std::exchange(guardFeatures, {});
    analyzeBody(job.bodyScope, job.captures, false, nullptr, job.body.get(), ReturnKind::Plain, voidType);
    funcFeatures = std::move(outerFeatures);
    guardFeatures = std::move(outerGuards);
    for (const SymbolInfo* capture : job.captures) {
        const TypeInfo captureType = typeInfoFromSymbol(capture);
        if (containsScalableSimd(captureType)) {
            reportError(job, "job 不能捕获 " + capture->name + "：simd<T> 没有编译期大小");
            continue;
        }
        std::string why;
        if (unsafeDepth == 0 && !isShareable(captureType, why)) {
            reportError(job, "job 不能捕获 " + capture->name + "（" + describeType(captureType) + "）：" + why);
        }
    }
}

// async 函数的参数由协程自己持有：函数可能在调用方的语句结束之后才继续执行
void SemanticAnalyzer::markAsyncParams(Scope* bodyScope, const ParamList* params)
{
    if (!bodyScope || !params) return;
    for (const auto& p : params->params) {
        if (SymbolInfo* s = bodyScope->lookupLocal(p->ident)) s->escapes = true;
    }
}

// await t / await f(x)
void SemanticAnalyzer::analyzeAwait(AwaitExpr& expr)
{
    TypeInfo none{ SymbolKind::Invalid, {}, 0 };
    none.isVoid = true;
    expr.type = none;
    if (!inAsync) {
        analyzeExpr(*expr.operand);
        reportError(expr, "await 只能写在 async 函数或 async { ... } 里");
        return;
    }
    if (returnKind == ReturnKind::Defer) {
        analyzeExpr(*expr.operand);
        reportError(expr, "defer 里不能 await");
        return;
    }
    // 操作数是 async 函数的调用：先建好结果的 task，再把 (__actx, task) 加到实参末尾
    SymbolInfo* callee = nullptr;
    ArgList** argsSlot = nullptr;
    std::unique_ptr<ArgList>* argsOwner = nullptr;
    if (auto* call = dynamic_cast<FuncCallExpr*>(expr.operand.get())) {
        callee = currentScope->lookup(call->name->ident);
        argsOwner = &call->args;
    } else if (auto* mcall = dynamic_cast<MethodCallExpr*>(expr.operand.get())) {
        callee = moduleMember(mcall->target.get(), mcall->method->ident);
        argsOwner = &mcall->args;
    }
    (void)argsSlot;
    const bool asyncCall = callee && callee->kind == SymbolKind::Function && callee->funcDef && callee->funcDef->isAsync;
    expr.taskVar = "__await" + std::to_string(++awaitCounter);
    TypeInfo taskType;
    if (asyncCall) {
        const TypeInfo result = callee->funcDef->asyncResult;
        TypeInfo elem = result;
        if (elem.isVoid) {
            elem = TypeInfo{ SymbolKind::Int, {}, 0 };
            elem.intBits = 1;
            elem.isUnsigned = true;
        }
        auto init = std::make_unique<FuncCallExpr>(std::make_unique<IdentExpr>("__task_new"), nullptr);
        init->typeArgs.push_back(elem);
        init->lineno = expr.lineno;
        init->column = expr.column;
        init->fileId = expr.fileId;
        expr.taskInit = std::move(init);
        analyzeExpr(*expr.taskInit);
        taskType = evaluateExprType(expr.taskInit.get());
        declareVariable(expr, expr.taskVar, taskType);
        auto& args = *argsOwner;
        if (!args) args = std::make_unique<ArgList>(std::vector<std::unique_ptr<Expr>>{});
        if (!args->names.empty()) { args->names.push_back(""); args->names.push_back(""); }
        args->args.push_back(std::make_unique<IdentExpr>("__actx"));
        args->args.push_back(std::make_unique<IdentExpr>(expr.taskVar));
        for (size_t i = args->args.size() - 2; i < args->args.size(); ++i) {
            args->args[i]->lineno = expr.lineno;
            args->args[i]->column = expr.column;
            args->args[i]->fileId = expr.fileId;
        }
        const bool outer = std::exchange(allowAsyncCall, true);
        analyzeExpr(*expr.operand);
        allowAsyncCall = outer;
        expr.start = std::move(expr.operand);
        if (!result.isVoid) expr.type = result;
    } else {
        analyzeExpr(*expr.operand);
        taskType = evaluateExprType(expr.operand.get());
        const std::string name = describeType(taskType);
        if (taskType.kind != SymbolKind::Class || name.rfind("task<", 0) != 0) {
            if (taskType.kind != SymbolKind::Invalid) {
                reportError(*expr.operand, "await 只能等 task<T> 或 async 函数的调用，实际为 " + name);
            }
            return;
        }
        expr.taskInit = std::move(expr.operand);
        declareVariable(expr, expr.taskVar, taskType);
    }
    expr.scopeAt = currentScope;
    const auto member = [&](const char* method, std::vector<std::unique_ptr<Expr>> list) {
        auto call = std::make_unique<MethodCallExpr>(std::make_unique<IdentExpr>(expr.taskVar), std::make_unique<IdentExpr>(method),
                                                     list.empty() ? nullptr : std::make_unique<ArgList>(std::move(list)));
        call->lineno = expr.lineno;
        call->column = expr.column;
        call->fileId = expr.fileId;
        analyzeExpr(*call);
        return call;
    };
    std::vector<std::unique_ptr<Expr>> reg;
    reg.push_back(std::make_unique<IdentExpr>("__actx"));
    reg.push_back(std::make_unique<CoroFrameExpr>());
    for (auto& e : reg) { e->lineno = expr.lineno; e->column = expr.column; e->fileId = expr.fileId; }
    expr.registerCall = member("__await", std::move(reg));
    expr.waitCall = member("wait", {});
    if (!asyncCall) expr.type = evaluateExprType(expr.waitCall.get());
}

void SemanticAnalyzer::analyzeLambda(LambdaExpr& lambda)
{
    resolveParams(lambda.params.get());
    resolveDefaults(lambda.params.get(), "匿名函数");
    resolveType(lambda, lambda.returnType, true);
    if (&lambda == parallelLambda) {
        parallelLambda = nullptr;
        parallelPending = true;
    }
    auto outerFeatures = std::exchange(funcFeatures, {});
    auto outerGuards = std::exchange(guardFeatures, {});
    if (lambda.isAsync) {
        resolveType(lambda, lambda.asyncResult, true);
        if (isTupleType(lambda.asyncResult)) reportError(lambda, "async 块只能返回一个值");
        nextBodyAsync = true;
    }
    analyzeBody(lambda.bodyScope, lambda.captures, true, lambda.params.get(), lambda.body.get(),
                ReturnKind::Value, lambda.isAsync ? lambda.asyncResult : lambda.returnType, &lambda);
    if (lambda.isAsync) markAsyncParams(lambda.bodyScope, lambda.params.get());
    funcFeatures = std::move(outerFeatures);
    guardFeatures = std::move(outerGuards);
    for (const SymbolInfo* capture : lambda.captures) {
        if (containsScalableSimd(typeInfoFromSymbol(capture))) {
            reportError(lambda, "匿名函数不能捕获 " + capture->name + "：simd<T> 没有编译期大小");
        }
        // spawn -> T { ... } 的函数体在别的线程上运行：捕获和 spawn 一样必须可以共享
        std::string why;
        if (lambda.sendable && unsafeDepth == 0 && !isShareable(typeInfoFromSymbol(capture), why)) {
            reportError(lambda, "spawn 不能捕获 " + capture->name + "（" + describeType(typeInfoFromSymbol(capture)) + "）：" + why);
        }
    }
}

// defer 的语句体在作用域出口执行，不能改变控制流
void SemanticAnalyzer::analyzeDefer(DeferStmt& defer)
{
    enterScope();
    const int outerLoopDepth = std::exchange(loopDepth, 0);
    const ReturnKind outerReturnKind = std::exchange(returnKind, ReturnKind::Defer);
    analyzeStmts(defer.body.get());
    returnKind = outerReturnKind;
    loopDepth = outerLoopDepth;
    exitScope();
}

void SemanticAnalyzer::analyzeClass(ClassDecl& cls)
{
    const std::string& name = cls.name->ident;
    currentClass = &cls;
    classScope = enterScope();
    // 字段登记在类作用域中，仅用于提示需要写作 this.x
    for (const auto& [fieldName, type] : classSymbols[name]->classFields) {
        declareSymbol(fieldName, SymbolInfo{ fieldName, type });
    }
    for (auto& ctor : cls.ctors) {
        analyzeCtorStart(*ctor);
        inCtor = true;
        analyzeMember(*ctor, ctor->bodyScope, ctor->params.get(), ctor->body.get(), nullptr, ReturnKind::Plain);
        inCtor = false;
        leadingSuper = nullptr;
    }
    if (cls.dtor) {
        analyzeMember(*cls.dtor, cls.dtor->bodyScope, nullptr, cls.dtor->body.get(), nullptr, ReturnKind::Plain);
    }
    for (auto& method : cls.methods) {
        analyzeMember(*method, method->bodyScope, method->params.get(), method->body.get(),
                      method->return_value.get(), ReturnKind::Value, method->returnType);
    }
    exitScope();
    classScope = nullptr;
    currentClass = nullptr;
}

// 子类构造函数以 super(...) 开头；省略时自动调用父类的无参构造函数
void SemanticAnalyzer::analyzeCtorStart(CtorDecl& ctor)
{
    auto base = classBases.find(currentClass->name->ident);
    if (base == classBases.end()) return;
    if (!ctor.body->stmts.empty()) {
        auto* first = dynamic_cast<ExprStmt*>(ctor.body->stmts[0].get());
        auto* super = first ? dynamic_cast<SuperCallExpr*>(first->expr.get()) : nullptr;
        if (super && super->method.empty()) {
            leadingSuper = super;
            return;
        }
    }
    ctor.implicitSuper = true;
    std::string owner = base->second;
    while (classCtorArities[owner].empty() && classBases.count(owner)) owner = classBases[owner];
    if (!classCtorArities[owner].empty() && !findCtor(owner, 0)) {
        reportError(ctor, "父类 " + base->second + " 没有无参构造函数，需要在构造函数开头调用 super(...)");
    }
}

void SemanticAnalyzer::analyzeMember(ASTNode& member, Scope*& bodyScope, ParamList* params, StmtList* body,
                                     Expr* returnValue, ReturnKind kind, const TypeInfo& type)
{
    member.scope = currentScope;
    enterScope();
    bodyScope = currentScope;
    returnKind = kind;
    returnType = type;
    declareSymbol("this", SymbolInfo{ "this", TypeInfo{ SymbolKind::Class, {}, 1, false, currentClass->name->ident } });
    declareParams(params);
    analyzeStmts(body);
    if (returnValue) analyzeExpr(*returnValue);
    else if (kind == ReturnKind::Value && body && needsReturnCheck(type) && !alwaysExits(body)) {
        reportMissingReturn(member, body, type);
    }
    returnKind = ReturnKind::None;
    exitScope();
}

const FieldDecl* SemanticAnalyzer::findFieldDecl(const std::string& className, const std::string& name, std::string* owner)
{
    std::string cls = className;
    for (size_t guard = 0; guard < 256 && !cls.empty(); ++guard) {
        auto it = classDecls.find(cls);
        if (it == classDecls.end()) return nullptr;
        for (const auto& field : it->second->fields) {
            if (field->name->ident == name) {
                if (owner) *owner = cls;
                return field.get();
            }
        }
        auto base = classBases.find(cls);
        if (base == classBases.end()) return nullptr;
        cls = base->second;
    }
    return nullptr;
}

// 给 readonly 字段赋值：只允许在声明它的类的构造函数里写 this.x；
// 按值存放的 readonly 字段（struct、数组）连同其内部都不能修改
void SemanticAnalyzer::checkReadonlyField(Expr& target)
{
    Expr* node = &target;
    bool direct = true;
    while (node) {
        Expr* parent = nullptr;
        std::string fieldName;
        if (auto* member = dynamic_cast<MemberAccessExpr*>(node)) {
            parent = member->target.get();
            fieldName = member->member->ident;
        } else if (auto* sub = dynamic_cast<ArraySubscriptExpr*>(node)) {
            TypeInfo arrayType = evaluateExprType(sub->array.get());
            if (arrayType.kind != SymbolKind::Array) return; // 容器元素：容器本身是引用
            node = sub->array.get();
            direct = false;
            continue;
        } else {
            // 一路都是按值存放的成员或数组元素：根变量是 const/readonly 时整个值都不能修改
            auto* root = dynamic_cast<IdentExpr*>(node);
            if (node != &target && root && root->symbol && (root->symbol->isConst || root->symbol->isReadonly)) {
                reportError(target, std::string("不能修改") + (root->symbol->isConst ? "常量 " : "只读变量 ")
                                    + root->ident + " 的成员或元素：它是按值存放的");
            }
            return;
        }
        TypeInfo parentType = evaluateExprType(parent);
        if (parentType.kind != SymbolKind::Class || parentType.className.empty()) return;
        std::string owner;
        const FieldDecl* field = findFieldDecl(parentType.className, fieldName, &owner);
        if (field && field->isReadonly) {
            auto* self = dynamic_cast<IdentExpr*>(parent);
            const bool inOwnCtor = direct && inCtor && currentClass && currentClass->name->ident == owner
                && self && self->ident == "this";
            if (!inOwnCtor) {
                if (structTypeNames.count(owner)) {
                    reportError(target, "不能修改只读字段 " + fieldName + "：struct 的 readonly 字段只能在构造时给出，例如 "
                                        + owner + "(" + fieldName + ": ...)");
                } else {
                    reportError(target, "不能修改只读字段 " + fieldName + "：readonly 字段只能在 " + owner
                                        + " 的构造函数里通过 this." + fieldName + " 赋值");
                }
                return;
            }
        }
        // 父对象是引用时，修改的是另一个对象，不再向上检查
        if (parentType.pointerLevel > 0) return;
        node = parent;
        direct = false;
    }
}

void SemanticAnalyzer::analyzeTarget(Expr& target, const std::string& message)
{
    analyzeExpr(target);
    if (!parallelFrames.empty()) {
        const Expr* root = &target;
        for (;;) {
            if (auto* m = dynamic_cast<const MemberAccessExpr*>(root)) root = m->target.get();
            else if (auto* s = dynamic_cast<const ArraySubscriptExpr*>(root)) root = s->array.get();
            else break;
        }
        auto* id = dynamic_cast<const IdentExpr*>(root);
        if (id && id->symbol && parallelFrames.back().uses.count(id->symbol)) {
            reportError(target, "并行执行的代码不能修改外部的 " + id->ident + "：几个线程会同时写它；"
                                "结果请写进 std.parallel_chunks 分给这一块的 span，或用 std.parallel_reduce 汇总");
        }
    }
    if (!isLValue(&target)) {
        reportError(target, message);
        return;
    }
    checkReadonlyField(target);
    if (auto* sub = dynamic_cast<ArraySubscriptExpr*>(&target)) {
        TypeInfo baseType = evaluateExprType(sub->array.get());
        if (isSimdType(baseType)) {
            reportError(target, "simd 的通道不能单独赋值；用 v = v.with(i, x) 得到改了一个通道的新值");
        }
        if (isSpanType(baseType) && spanElemType(baseType).isReadonly) {
            reportError(target, "不能修改只读视图 " + describeType(baseType) + " 的元素");
        }
    }
    if (auto* ident = dynamic_cast<IdentExpr*>(&target)) {
        if (!ident->symbol) return;
        if (ident->symbol->isConst) reportError(target, "不能修改常量：" + ident->ident);
        else if (ident->symbol->isReadonly) reportError(target, "不能修改只读变量：" + ident->ident);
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
    struct CloseStmt { std::vector<int>& open; ~CloseStmt() { open.pop_back(); } };
    openStmts.push_back(++stmtCounter);
    CloseStmt closeStmt{ openStmts };
    if (auto decl = dynamic_cast<DeclareStmt*>(&stmt)) {
        // 先分析初值再声明：初值中的同名变量指向外层
        TypeInfo& type = decl->name->type;
        const bool wantConst = type.isConst;
        const bool wantReadonly = type.isReadonly;
        if (!type.isInferred) resolveType(*decl, type);
        if (decl->expr) {
            analyzeExpr(*decl->expr);
            if (type.isInferred) {
                TypeInfo inferred = evaluateExprType(decl->expr.get());
                if (inferred.isVoid && inferred.pointerLevel == 0) {
                    reportError(*decl, "不能用无返回值的调用初始化变量：" + decl->name->ident);
                } else if (isTupleType(inferred)) {
                    reportError(*decl, "右侧得到 " + std::to_string(inferred.typeParams.size())
                                       + " 个值，需要写作 let a, b = ...（不需要的位置用 _）");
                    type = inferred; // 下面的 expectType 不再重复报错
                } else if (inferred.kind != SymbolKind::Invalid) {
                    type = inferred;
                    if (wantConst && (type.kind == SymbolKind::Float || type.isFloat) && type.pointerLevel == 0
                        && !hasExplicitF32(decl->expr.get())) {
                        type.floatBits = 64;
                    }
                    // struct 方法里的 this 是指向接收者的指针；let c = this 得到一份副本
                    if (type.kind == SymbolKind::Class && type.pointerLevel == 1 && structTypeNames.count(type.className)) {
                        type.pointerLevel = 0;
                    }
                }
                type.isInferred = false;
            }
            type.isConst = wantConst;
            type.isReadonly = wantReadonly;
            expectType(*decl, type, decl->expr.get());
            if (evalComptimeFlag("no_alloc")) {
                if (auto* list = dynamic_cast<ListExpr*>(decl->expr.get()); list && list->type.kind == SymbolKind::Vector) {
                    reportError(*decl, "--no-alloc 模式下禁止隐式分配 vector：" + decl->name->ident);
                }
            }
        } else {
            if (wantConst) reportError(*decl, "const 常量声明必须初始化：" + decl->name->ident);
            else if (wantReadonly) reportError(*decl, "readonly 只读变量声明必须初始化：" + decl->name->ident);
            if (evalComptimeFlag("no_alloc") && isContainerType(type)) {
                reportError(*decl, "--no-alloc 模式下禁止隐式分配堆容器：" + decl->name->ident);
            }
        }
        if (evalComptimeFlag("freestanding") && type.kind == SymbolKind::Channel) {
            reportError(*decl, "--freestanding 模式下不可使用 channel");
        }
        declareVariable(*decl, decl->name->ident, type);
        if (isSpanType(type) && decl->expr) {
            if (SymbolInfo* sym = currentScope->lookupLocal(decl->name->ident)) {
                sym->spanOriginScope = findLocalSpanOrigin(decl->expr.get(), [&](const std::string& n) { return findSymbolScope(n); });
            }
        }
        if (wantConst && decl->expr) {
            ConstEvalValue cval;
            if (!tryEvalConstExpr(decl->expr.get(), cval)) {
                reportError(*decl, "const 常量必须使用编译期常量表达式初始化：" + decl->name->ident);
            } else if (!constValueFits(type, cval)) {
                reportError(*decl, "const 常量的初值类型不匹配：" + decl->name->ident);
            } else if (SymbolInfo* sym = currentScope->lookupLocal(decl->name->ident)) {
                storeConstValue(*sym, type, cval);
            }
        }
    } else if (auto assign = dynamic_cast<AssignStmt*>(&stmt); assign && dynamic_cast<IdentExpr*>(assign->name.get())
               && static_cast<IdentExpr*>(assign->name.get())->ident == "_") {
        if (!assign->compoundOp.empty()) reportError(*assign, "不能对 _ 使用复合赋值");
        analyzeExpr(*assign->expr);
    } else if (auto assign = dynamic_cast<AssignStmt*>(&stmt); assign && analyzeOperatorAssign(*assign)) {
        // 运算符重载的赋值已处理
    } else if (auto assign = dynamic_cast<AssignStmt*>(&stmt)) {
        analyzeTarget(*assign->name, "赋值目标必须是变量、元素或成员");
        analyzeExpr(*assign->expr);
        TypeInfo lhsType = evaluateExprType(assign->name.get());
        expectType(*assign, lhsType, assign->expr.get());
        if (assign->compoundOp == "l" || assign->compoundOp == "r") {
            checkConstShift(*assign->expr, lhsType, assign->expr.get());
        }
        if (isSpanType(lhsType)) {
            if (auto* id = dynamic_cast<IdentExpr*>(assign->name.get()); id && id->symbol) {
                Scope* targetDeclScope = findSymbolScope(id->ident);
                Scope* originScope = findLocalSpanOrigin(assign->expr.get(), [&](const std::string& n) { return findSymbolScope(n); });
                if (isStrictAncestorScope(targetDeclScope, originScope)) {
                    reportError(*assign, "span 不能指向比它生命周期更短的局部数组");
                }
                id->symbol->spanOriginScope = originScope;
            }
        }
    } else if (auto ifStmt = dynamic_cast<IfStmt*>(&stmt)) {
        analyzeBoolExpr(*ifStmt->condition);
        checkScalarCondition(*ifStmt->condition);
        ifStmt->ifScope = enterScope();
        guardFeatures.push_back(guardedFeatures(*ifStmt->condition));
        analyzeStmts(ifStmt->if_body.get());
        guardFeatures.pop_back();
        exitScope();
        if (ifStmt->else_body) {
            ifStmt->elseScope = enterScope();
            analyzeStmts(ifStmt->else_body.get());
            exitScope();
        }
    } else if (auto whileStmt = dynamic_cast<WhileStmt*>(&stmt)) {
        useLoopDepth++;
        analyzeBoolExpr(*whileStmt->condition);
        checkScalarCondition(*whileStmt->condition);
        whileStmt->loopBodyScope = enterScope();
        loopDepth++;
        analyzeStmts(whileStmt->loop_body.get());
        loopDepth--;
        useLoopDepth--;
        exitScope();
    } else if (auto forStmt = dynamic_cast<ForStmt*>(&stmt)) {
        forStmt->loopBodyScope = enterScope();
        if (forStmt->init) analyzeStmt(*forStmt->init);
        useLoopDepth++;
        analyzeBoolExpr(*forStmt->condition);
        checkScalarCondition(*forStmt->condition);
        if (forStmt->step) analyzeStmt(*forStmt->step);
        loopDepth++;
        analyzeStmts(forStmt->loop_body.get());
        loopDepth--;
        useLoopDepth--;
        exitScope();
    } else if (auto funcDefStmt = dynamic_cast<Func*>(&stmt)) {
        const std::string& funcName = funcDefStmt->name->ident;
        if (checkSameScopeSymbolExists(funcName)) {
            reportError(*funcDefStmt, "函数 " + funcName + " 重定义");
            return;
        }
        if (isReservedFunction(funcName)) {
            reportError(*funcDefStmt, funcName + " 是内置函数，不能重新定义");
            return;
        }
        resolveParams(funcDefStmt->params.get());
        resolveDefaults(funcDefStmt->params.get());
        resolveType(*funcDefStmt, funcDefStmt->returnType, true);
        declareSymbol(funcName, SymbolInfo{ funcName, *funcDefStmt });
        checkDispatch(*funcDefStmt, false);
        analyzeFunc(*funcDefStmt);
    } else if (auto exprStmt = dynamic_cast<ExprStmt*>(&stmt)) {
        analyzeExpr(*exprStmt->expr);
        if (!dynamic_cast<NewExpr*>(exprStmt->expr.get()) && endsWithError(evaluateExprType(exprStmt->expr.get()))) {
            reportWarningAt(*exprStmt, "语义分析", "返回的 error 被忽略；可以用 try 传播，或写作 let _ = ... 明确丢弃");
        }
    } else if (auto deferStmt = dynamic_cast<DeferStmt*>(&stmt)) {
        analyzeDefer(*deferStmt);
    } else if (auto deleteStmt = dynamic_cast<DeleteStmt*>(&stmt)) {
        analyzeExpr(*deleteStmt->target);
    } else if (auto spawnStmt = dynamic_cast<SpawnStmt*>(&stmt)) {
        analyzeSpawn(*spawnStmt);
    } else if (dynamic_cast<BreakStmt*>(&stmt)) {
        if (loopDepth <= 0) reportError(stmt, "break 语句只能在循环内使用");
    } else if (dynamic_cast<ContinueStmt*>(&stmt)) {
        if (loopDepth <= 0) reportError(stmt, "continue 语句只能在循环内使用");
    } else if (auto retStmt = dynamic_cast<ReturnStmt*>(&stmt)) {
        analyzeReturn(*retStmt);
    } else if (auto multiDeclare = dynamic_cast<MultiDeclareStmt*>(&stmt)) {
        analyzeMultiDeclare(*multiDeclare);
    } else if (auto multiAssign = dynamic_cast<MultiAssignStmt*>(&stmt)) {
        analyzeMultiAssign(*multiAssign);
    } else if (auto forIn = dynamic_cast<ForInStmt*>(&stmt)) {
        analyzeForIn(*forIn);
    } else if (auto unsafeStmt = dynamic_cast<UnsafeStmt*>(&stmt)) {
        unsafeStmt->bodyScope = enterScope();
        unsafeDepth++;
        analyzeStmts(unsafeStmt->body.get());
        unsafeDepth--;
        exitScope();
    } else if (auto asmStmt = dynamic_cast<AsmStmt*>(&stmt)) {
        if (unsafeDepth == 0) {
            reportError(*asmStmt, "内联汇编 asm 只能在 unsafe 块中使用");
        }
        for (auto& a : asmStmt->args) analyzeExpr(*a);
    } else if (auto matchStmt = dynamic_cast<MatchStmt*>(&stmt)) {
        analyzeMatch(*matchStmt);
    } else if (auto selectStmt = dynamic_cast<SelectStmt*>(&stmt)) {
        analyzeSelect(*selectStmt);
    }
}

// for x in list：vector / deque 的元素、map 的键、string 的字节、channel 的消息
void SemanticAnalyzer::analyzeForIn(ForInStmt& stmt)
{
    if (!stmt.maskName.empty()) {
        // for (i, m) in simd<T>.steps(n)：i 是这一轮的起点，m 是 [i, n) 里的通道
        auto* steps = dynamic_cast<SimdExpr*>(stmt.iterable.get());
        if (!steps || steps->op != "steps") {
            analyzeExpr(*stmt.iterable);
            reportError(*stmt.iterable, "for (i, m) in 只能遍历 simd<T>.steps(n) 或 simd<T, N>.steps(n)");
            return;
        }
        simdStepsHere = true;
        analyzeExpr(*stmt.iterable);
        simdStepsHere = false;
        stmt.iterableType = steps->type;
        stmt.elemType = i64Type;
        // RVV 上可伸缩向量按 vl 读写（vsetvli），不用掩码
        stmt.evl = steps->type.lanes < 0 && getComptimeValue("arch") == "riscv64" && scalableAllowed();
        stmt.loopBodyScope = enterScope();
        useLoopDepth++;
        declareVariable(stmt, stmt.valName, i64Type);
        declareVariable(stmt, stmt.maskName, simdMaskType(steps->type.lanes));
        // 两个都不能改：掩码和长度一直对应，读写才能按长度
        if (auto* s = currentScope->lookupLocal(stmt.valName)) s->isReadonly = true;
        if (auto* s = currentScope->lookupLocal(stmt.maskName)) s->isReadonly = true;
        loopDepth++;
        analyzeStmts(stmt.body.get());
        loopDepth--;
        useLoopDepth--;
        exitScope();
        return;
    }
    analyzeExpr(*stmt.iterable);
    // for x in [a, b, c] 用定长数组遍历，避免每轮在堆上分配 vector
    if (auto* list = dynamic_cast<ListExpr*>(stmt.iterable.get());
        list && list->type.kind == SymbolKind::Vector && !list->elements.empty()) {
        TypeInfo elem = containerElemType(list->type);
        if (elem.kind != SymbolKind::Invalid && !elem.isVoid && !containsSpan(elem)) {
            TypeInfo arrType{ SymbolKind::Array, { static_cast<int>(list->elements.size()) }, 0, elem.isFloat };
            arrType.intBits = elem.intBits;
            arrType.isUnsigned = elem.isUnsigned;
            arrType.floatBits = elem.floatBits;
            arrType.typeParams.push_back(elem);
            list->type = std::move(arrType);
        }
    }
    const TypeInfo type = stmt.iterableType = evaluateExprType(stmt.iterable.get());
    const bool isValue = type.pointerLevel == 0;
    if (isValue && isStringType(type)) {
        stmt.elemType = subscriptElemType(type);
    } else if (isValue && type.kind == SymbolKind::Map) {
        stmt.elemType = containerKeyType(type);
    } else if (isValue && type.kind == SymbolKind::Array && type.dims.size() == 1) {
        stmt.elemType = arrayElemType(type);
    } else if (isValue && isSpanType(type)) {
        stmt.elemType = spanElemType(type);
    } else if (isValue && (type.kind == SymbolKind::Vector || type.kind == SymbolKind::Deque || type.kind == SymbolKind::Channel)) {
        stmt.elemType = containerElemType(type);
    } else if (type.kind != SymbolKind::Invalid) {
        reportError(stmt, "for-in 可以遍历 vector、deque、map、string 与 channel，实际为 " + describeType(type));
    }
    stmt.elemType.isConst = false;
    stmt.elemType.isReadonly = false;
    stmt.loopBodyScope = enterScope();
    useLoopDepth++; // 循环变量每一轮都是新的值
    declareVariable(stmt, stmt.valName, stmt.elemType);
    loopDepth++;
    analyzeStmts(stmt.body.get());
    loopDepth--;
    useLoopDepth--;
    exitScope();
}

// 检查可以输出的值；error 替换为其消息
void SemanticAnalyzer::analyzePrintable(std::unique_ptr<Expr>& expr, const FormatSpec& spec)
{
    const int errorsBefore = errorCount;
    analyzeExpr(*expr);
    if (errorCount != errorsBefore) return;
    TypeInfo type = evaluateExprType(expr.get());
    if (isErrorType(type)) {
        std::vector<std::unique_ptr<Expr>> args;
        const int line = expr->lineno, column = expr->column;
        args.push_back(std::move(expr));
        auto call = std::make_unique<FuncCallExpr>(std::make_unique<IdentExpr>("__error_text"), std::make_unique<ArgList>(std::move(args)));
        call->lineno = line;
        call->column = column;
        call->fileId = currentFileId;
        analyzeCall(*call);
        call->scope = currentScope;
        expr = std::move(call);
        type = stringType;
    }
    if (isSimdType(type)) {
        reportError(*expr, describeType(type) + " 不能直接打印；请打印各个通道，例如 v[0]");
        return;
    }
    const bool isPointer = (type.pointerLevel > 0 && !isFuncValueType(type)) || isRawPtrType(type);
    const bool isNumber = !isPointer && (type.kind == SymbolKind::Int || type.kind == SymbolKind::Float || type.kind == SymbolKind::Enum);
    if (!isPointer && !isNumber && !isStringType(type)) {
        reportError(*expr, "不能输出类型为 " + describeType(type) + " 的值");
        return;
    }
    if (!spec.type) return;
    const bool isInteger = isNumber && ((type.kind == SymbolKind::Int && type.intBits != 1) || type.kind == SymbolKind::Enum);
    const bool fits = spec.type == 's' ? isStringType(type)
        : spec.type == 'f' || spec.type == 'e' ? isInteger || type.kind == SymbolKind::Float : isInteger;
    if (!fits) reportError(*expr, std::string("格式 ") + spec.type + " 不能用于类型 " + describeType(type));
}

// let line, ok = readln();
void SemanticAnalyzer::expandReadln(std::unique_ptr<Expr>& expr, size_t count)
{
    if (count != 2 || !dynamic_cast<ReadlnExpr*>(expr.get())) return;
    auto call = std::make_unique<FuncCallExpr>(std::make_unique<IdentExpr>("__readln"), nullptr);
    call->lineno = expr->lineno;
    call->column = expr->column;
    call->fileId = expr->fileId;
    expr = std::move(call);
}

// 返回的 span 不能指向本函数的局部内存（局部定长数组、值类型参数和局部 struct 里的数组）
void SemanticAnalyzer::checkReturnedSpans(const ReturnStmt& stmt)
{
    std::vector<const Expr*> values;
    if (auto* tuple = dynamic_cast<const TupleExpr*>(stmt.value.get())) {
        for (const auto& e : tuple->elements) values.push_back(e.get());
    } else {
        values.push_back(stmt.value.get());
    }
    for (const Expr* value : values) {
        if (!isSpanType(evaluateExprType(value))) continue;
        Scope* origin = findLocalSpanOrigin(value, [&](const std::string& n) { return findSymbolScope(n); });
        if (!origin) continue;
        bool local = false;
        for (Scope* s = currentScope; s && s != moduleScope; s = s->getParent()) {
            if (s == origin) { local = true; break; }
        }
        if (local) {
            reportError(*value, "返回的 span 指向本函数的局部内存，函数返回后就失效了；"
                                "可以返回 vector，或从对象字段、vector、Mapping 取 span");
        }
    }
}

// 多返回值不能直接参与运算或比较，要先解构
bool SemanticAnalyzer::rejectTupleOperand(const Expr& operand, const TypeInfo& type)
{
    if (!isTupleType(type)) return false;
    std::string hint;
    if (type.typeParams.size() == 2 && isErrorType(type.typeParams[1])) {
        hint = "，例如 let v, err = ...; if (err != nil) { ... }";
    } else {
        hint = "，例如 let a, b = ...（不需要的位置用 _）";
    }
    reportError(operand, "这个调用返回 " + std::to_string(type.typeParams.size()) + " 个值 " + describeType(type)
                         + "，不能直接参与运算或比较；请先解构" + hint);
    return true;
}

void SemanticAnalyzer::analyzeReturn(ReturnStmt& stmt)
{
    if (returnKind == ReturnKind::None) {
        reportError(stmt, "return 语句只能在函数内使用");
    } else if (returnKind == ReturnKind::Defer) {
        reportError(stmt, "defer 中不能使用 return");
    } else if (stmt.value && returnKind == ReturnKind::Plain) {
        reportError(stmt, "构造函数、析构函数与 spawn 块不能返回值");
    }
    if (inAsync && returnKind == ReturnKind::Value) {
        // async：结果交给 __atask（等它的 await 由此恢复），然后结束协程
        if (stmt.value && returnType.isVoid) {
            analyzeExpr(*stmt.value);
            reportError(stmt, "没有声明结果类型的 async 函数不能返回值");
            return;
        }
        if (!stmt.value && !returnType.isVoid) {
            reportError(stmt, "async 函数需要返回 " + describeType(returnType));
            return;
        }
        std::vector<std::unique_ptr<Expr>> list;
        if (stmt.value) list.push_back(std::move(stmt.value));
        else list.push_back(std::make_unique<NumberExpr>(1, 1));
        list.back()->lineno = stmt.lineno;
        list.back()->column = stmt.column;
        auto call = std::make_unique<MethodCallExpr>(std::make_unique<IdentExpr>("__atask"), std::make_unique<IdentExpr>("__finish"),
                                                     std::make_unique<ArgList>(std::move(list)));
        call->lineno = stmt.lineno;
        call->column = stmt.column;
        call->fileId = stmt.fileId;
        analyzeExpr(*call);
        stmt.asyncFinish = std::move(call);
        return;
    }
    if (!stmt.value) return;
    analyzeExpr(*stmt.value);
    if (returnKind != ReturnKind::Value) return;
    if (containsSpan(returnType)) checkReturnedSpans(stmt);
    if (returnType.isVoid) {
        TypeInfo type = evaluateExprType(stmt.value.get());
        type.isInferred = type.isConst = type.isReadonly = false;
        reportError(stmt, "函数没有声明返回类型，不能返回值；要返回 " + describeType(type) + " 请在参数列表后写 -> "
                          + describeType(type));
        return;
    }
    expectType(stmt, returnType, stmt.value.get());

    const size_t expected = isTupleType(returnType) ? returnType.typeParams.size() : 1;
    auto* values = dynamic_cast<TupleExpr*>(stmt.value.get());
    const TypeInfo type = evaluateExprType(stmt.value.get());
    const size_t actual = values ? values->elements.size() : isTupleType(type) ? type.typeParams.size() : 1;
    if (expected != actual) {
        reportError(stmt, "函数需要返回 " + std::to_string(expected) + " 个值，此处返回了 " + std::to_string(actual) + " 个");
    } else if (values) {
        values->type = returnType;
        values->isReturn = true;
        for (size_t i = 0; i < expected; ++i) expectType(stmt, returnType.typeParams[i], values->elements[i].get());
    }
}

// 分析产生多个值的右侧表达式，返回其类型；数量不符时报错并返回空类型
TypeInfo SemanticAnalyzer::analyzeMultiValue(const ASTNode& node, Expr& expr, size_t count)
{
    const int errorsBefore = errorCount;
    analyzeExpr(expr);
    if (errorCount != errorsBefore) return TypeInfo{};
    const TypeInfo type = evaluateExprType(&expr);
    const size_t actual = isTupleType(type) ? type.typeParams.size() : 1;
    if (actual == count && isTupleType(type)) return type;
    reportError(node, "左侧有 " + std::to_string(count) + " 个变量，右侧得到 " + std::to_string(actual) + " 个值");
    return TypeInfo{};
}

void SemanticAnalyzer::analyzeMultiDeclare(MultiDeclareStmt& stmt)
{
    std::vector<TypeInfo> types;
    auto* call = dynamic_cast<MethodCallExpr*>(stmt.expr.get());
    if (stmt.names.size() == 1) {
        analyzeExpr(*stmt.expr); // let _ = f();
        stmt.isNew.push_back(false);
        return;
    }
    expandReadln(stmt.expr, stmt.names.size());
    if (call && call->method->ident == "recv" && !call->args && stmt.names.size() == 2) {
        // let val, ok = ch.recv();
        const int errorsBefore = errorCount;
        analyzeExpr(*stmt.expr);
        const TypeInfo target = call->target ? evaluateExprType(call->target.get()) : TypeInfo{};
        if (target.kind == SymbolKind::Channel && target.pointerLevel == 0) {
            stmt.channelTypeInfo = target;
            types = { channelElemType(target), boolType };
        } else if (errorCount != errorsBefore) {
            types.resize(2);
        }
    }
    if (types.empty()) types = analyzeMultiValue(stmt, *stmt.expr, stmt.names.size()).typeParams;
    types.resize(stmt.names.size()); // 右侧有误时仍登记变量（类型未知），避免后续重复报错

    bool anyNew = false;
    bool allDiscard = true;
    for (size_t i = 0; i < stmt.names.size(); ++i) {
        const std::string& name = stmt.names[i];
        if (name != "_") allDiscard = false;
        SymbolInfo* existing = name == "_" ? nullptr : currentScope->lookupLocal(name);
        stmt.isNew.push_back(name != "_" && !existing);
        if (stmt.isNew.back()) {
            TypeInfo varType = types[i];
            varType.isConst = false;
            varType.isReadonly = false;
            declareSymbol(name, SymbolInfo{ name, varType });
            recordLocalDecl(name);
            anyNew = true;
        } else if (existing) {
            const TypeInfo type = typeInfoFromSymbol(existing);
            if (types[i].kind == SymbolKind::Invalid) continue;
            if (existing->kind == SymbolKind::Function || describeType(type) != describeType(types[i])) {
                reportError(stmt, "变量重定义：" + name + "（已有类型 " + describeType(type) + "，新值类型 "
                                  + describeType(types[i]) + "）");
            }
            existing->isAssigned = true;
        }
    }
    if (!anyNew && !allDiscard) reportError(stmt, "左侧没有新变量，赋值请去掉 let");
}

void SemanticAnalyzer::analyzeMultiAssign(MultiAssignStmt& stmt)
{
    for (auto& target : stmt.targets) {
        auto* ident = dynamic_cast<IdentExpr*>(target.get());
        if (ident && ident->ident == "_") target.reset();
        else analyzeTarget(*target, "赋值目标必须是变量、元素或成员");
    }
    expandReadln(stmt.expr, stmt.targets.size());
    analyzeMultiValue(stmt, *stmt.expr, stmt.targets.size());
}

// select { case val = ch.recv(): { ... } case ch.send(x): { ... } default: { ... } }
void SemanticAnalyzer::analyzeMatch(MatchStmt& match)
{
    analyzeExpr(*match.subject);
    match.subjectType = evaluateExprType(match.subject.get());
    const TypeInfo& subj = match.subjectType;
    const bool isTagged = isTaggedEnumType(subj);
    const bool isPlainEnum = subj.kind == SymbolKind::Enum && !isTagged;
    const bool isInt = subj.kind == SymbolKind::Int && subj.pointerLevel == 0;
    const bool isStr = isStringType(subj);
    if (!isTagged && !isPlainEnum && !isInt && !isStr && subj.kind != SymbolKind::Invalid) {
        reportError(match, "match 仅支持枚举、整数与字符串类型，实际为 " + describeType(subj));
    }

    bool hasDefault = false;
    std::set<std::string> coveredVariants;

    for (auto& arm : match.arms) {
        if (arm.isDefault) {
            if (hasDefault) reportErrorAt("语义分析", arm.lineno, arm.column, "match 中只能有一个 default 分支");
            hasDefault = true;
            arm.bodyScope = enterScope();
            analyzeStmts(arm.body.get());
            exitScope();
            continue;
        }
        arm.bodyScope = enterScope();
        for (auto& pat : arm.patterns) {
            if (isTagged) {
                const auto& info = taggedEnumLayouts[subj.className];
                std::string vname = pat.isVariantBinding ? pat.variantName : "";
                if (!pat.isVariantBinding) {
                    if (auto* id = dynamic_cast<IdentExpr*>(pat.expr.get())) vname = id->ident;
                    else if (auto* ma = dynamic_cast<MemberAccessExpr*>(pat.expr.get())) vname = ma->member->ident;
                }
                auto vit = std::find_if(info.variants.begin(), info.variants.end(),
                                        [&](const TaggedEnumVariantLayout& v) { return v.name == vname; });
                if (vit == info.variants.end()) {
                    reportErrorAt("语义分析", pat.lineno, pat.column, "枚举 " + subj.className + " 不存在变体：" + vname);
                    continue;
                }
                pat.resolvedTag = static_cast<int64_t>(vit->tag);
                coveredVariants.insert(vit->name);
                if (pat.isVariantBinding) {
                    if (pat.bindings.size() != vit->fields.size()) {
                        reportErrorAt("语义分析", pat.lineno, pat.column,
                                      "变体 " + vit->name + " 需要 " + std::to_string(vit->fields.size())
                                      + " 个绑定，实际为 " + std::to_string(pat.bindings.size()) + " 个");
                    } else if (arm.patterns.size() > 1) {
                        for (const auto& bname : pat.bindings) {
                            if (bname != "_") {
                                reportErrorAt("语义分析", pat.lineno, pat.column,
                                              "多模式分支中不能绑定具名变量（请使用 _ 忽略）：" + bname);
                            }
                        }
                    } else {
                        for (size_t f = 0; f < pat.bindings.size(); ++f) {
                            if (pat.bindings[f] == "_") continue;
                            declareVariable(match, pat.bindings[f], vit->fields[f].second);
                        }
                    }
                } else if (!vit->fields.empty()) {
                    reportErrorAt("语义分析", pat.lineno, pat.column,
                                  "变体 " + vit->name + " 带有负载，请写作 " + vit->name + "(...) 解构");
                }
            } else if (isPlainEnum) {
                if (pat.isVariantBinding) {
                    reportErrorAt("语义分析", pat.lineno, pat.column, "无负载枚举变体不支持解构绑定：" + pat.variantName);
                    continue;
                }
                std::string vname;
                if (auto* id = dynamic_cast<IdentExpr*>(pat.expr.get())) vname = id->ident;
                else if (auto* ma = dynamic_cast<MemberAccessExpr*>(pat.expr.get())) vname = ma->member->ident;
                auto& vmap = enumVariantSymbols[subj.className];
                auto vit = vmap.find(vname);
                if (vit == vmap.end()) {
                    reportErrorAt("语义分析", pat.lineno, pat.column, "枚举 " + subj.className + " 不存在成员：" + vname);
                } else {
                    pat.resolvedTag = vit->second.constIntValue;
                    coveredVariants.insert(vname);
                }
            } else if (pat.expr) {
                analyzeExpr(*pat.expr);
                expectType(match, subj, pat.expr.get());
            }
        }
        analyzeStmts(arm.body.get());
        exitScope();
    }

    if ((isInt || isStr) && !hasDefault) {
        reportError(match, "对整数或字符串做 match 必须包含 default 分支");
    } else if ((isTagged || isPlainEnum) && !hasDefault) {
        std::vector<std::string> missing;
        if (isTagged) {
            for (const auto& v : taggedEnumLayouts[subj.className].variants) {
                if (!coveredVariants.count(v.name)) missing.push_back(v.name);
            }
        } else if (enumDecls.count(subj.className)) {
            for (const auto& v : enumDecls[subj.className]->variants) {
                if (!coveredVariants.count(v.name)) missing.push_back(v.name);
            }
        }
        if (!missing.empty()) {
            std::string list;
            for (size_t i = 0; i < missing.size(); ++i) list += (i ? ", " : "") + missing[i];
            reportError(match, "match 未穷举枚举 " + subj.className + " 的所有变体，缺少：" + list);
        }
    }
}

void SemanticAnalyzer::analyzeSelect(SelectStmt& select)
{
    if (evalComptimeFlag("freestanding")) {
        reportError(select, "--freestanding 模式下不可使用 select（无通道运行时）");
    }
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
            if (!c->recvVarName.empty()) declareVariable(select, c->recvVarName, channelElemType(c->channelTypeInfo));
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
        if (frame->shared) symbol->escapes = true;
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

static std::string bestSuggestion(const std::string& target, const std::vector<std::string>& candidates)
{
    if (target.size() < 2) return "";
    std::string best;
    int bestDist = 3; // 仅推荐编辑距离 <= 2 的候选
    for (const auto& cand : candidates) {
        if (cand.empty() || cand.rfind("__", 0) == 0 || cand.find('.') != std::string::npos) continue;
        int d = editDistance(target, cand);
        if (d > 0 && d < bestDist && d < static_cast<int>(target.size())) {
            bestDist = d;
            best = cand;
        }
    }
    return best;
}

std::vector<const ASTNode*>* gToolRefs = nullptr;
LspProbe* gLspProbe = nullptr;

void SemanticAnalyzer::analyzeIdent(IdentExpr& ident)
{
    if (gToolRefs) gToolRefs->push_back(&ident);
    if (gLspProbe && ident.ident == "__lsp_hole") {
        gLspProbe->hit = true;
        gLspProbe->scope = currentScope;
        return;
    }
    ident.symbol = currentScope->lookup(ident.ident);
    if (!ident.symbol) {
        if (ident.ident.empty()) {
            reportError(ident, "变量名为空");
            return;
        }
        std::string hint = replacementHint(ident.ident);
        if (!hint.empty()) {
            reportError(ident, "变量未声明：" + ident.ident + hint);
            return;
        }
        auto bit = bareEnumHints[moduleScope].find(ident.ident);
        if (bit != bareEnumHints[moduleScope].end()) {
            reportErrorWithFixIt(ident, "语义分析",
                                 "枚举成员需要加上枚举类型名，请写作 " + bit->second, bit->second);
            return;
        }
        std::string sug = bestSuggestion(ident.ident, currentScope->visibleNames());
        if (!sug.empty()) {
            reportErrorWithFixIt(ident, "语义分析",
                                 "变量未声明：" + ident.ident + "（您是否想写 '" + sug + "'？）", sug);
        } else {
            reportError(ident, "变量未声明：" + ident.ident);
        }
        return;
    }
    Scope* declScope = findSymbolScope(ident.ident);
    if (classScope && declScope == classScope) {
        reportError(ident, "访问类字段需要写作 this." + ident.ident);
        return;
    }
    const SymbolKind kind = ident.symbol->kind;
    if (kind == SymbolKind::Function) {
        useFunctionAsValue(ident, *ident.symbol);
    } else if (kind == SymbolKind::Program
               || (kind == SymbolKind::Enum && enumSymbols.count(ident.symbol->className)
                   && enumSymbols[ident.symbol->className] == ident.symbol)
               || (kind == SymbolKind::Class && ident.symbol->className == ident.symbol->name
                   && classSymbols.count(ident.symbol->className)
                   && classSymbols[ident.symbol->className] == ident.symbol)) {
        reportError(ident, "不能作为值使用的标识符：" + ident.ident);
    } else if (!ident.symbol->isConst) {
        if (ident.symbol->kind == SymbolKind::Span && !captureFrames.empty()) {
            // 若在捕获帧内引用了外部 span 变量，报错禁止捕获
            bool inInner = true;
            for (Scope* walk = declScope; walk; walk = walk->getParent()) {
                if (walk == captureFrames.back().scope) { inInner = false; break; }
            }
            if (inInner) {
                reportError(ident, "span<T> 只能借用，不能被匿名函数或 spawn 捕获：" + ident.ident);
            }
        }
        addCapture(captureFrames, ident.symbol, declScope);
        if (!parallelFrames.empty() && outsideParallel(declScope)) parallelFrames.back().uses[ident.symbol].first++;
        if (localDecls.count(ident.symbol)) {
            localUses[ident.symbol].push_back({ &ident, useLoopDepth, captureFrames.size(), openStmts });
        }
    }
}

void SemanticAnalyzer::useFunctionAsValue(const ASTNode& node, SymbolInfo& function)
{
    // 外部函数的名字可以给 extern "C" func 类型的位置（C 函数指针）；用作闭包时由代码生成报错
    if (function.isBuiltin) {
        reportError(node, "内置函数 " + function.name + " 不能直接作为值使用，请用匿名函数包装");
    } else if (function.funcDef) {
        functionUses.push_back({ &node, function.funcDef });
    }
}

void SemanticAnalyzer::analyzeArgs(const ASTNode& node, const ArgList* args, const std::vector<TypeInfo>* paramTypes)
{
    if (!args) return;
    if (!args->names.empty()) {
        reportError(node, "这里的调用不接受具名实参");
        const_cast<ArgList*>(args)->names.clear();
    }
    for (size_t i = 0; i < args->args.size(); ++i) {
        analyzeExpr(*args->args[i]);
        if (paramTypes && i < paramTypes->size()) expectType(node, (*paramTypes)[i], args->args[i].get());
    }
}

// addr_of(x)：x 必须是值类型的左值（变量、字段、定长数组元素），结果是指向它的 rawptr<T>
// span 的批量写入与字节编解码：写入要求可写视图；fill / copy_from 的元素不能含受管字段（直接按字节复制）
void SemanticAnalyzer::checkSpanBulk(MethodCallExpr& call, const TypeInfo& span, const std::string& name, size_t argCount)
{
    const bool bulk = name == "fill" || name == "copy_from";
    const bool codec = name.starts_with("read_") || name.starts_with("write_");
    if (!bulk && !codec) return;
    const TypeInfo elem = spanElemType(span);
    const bool writes = bulk || name.starts_with("write_");
    if (writes && elem.isReadonly) {
        reportError(call, "span<readonly " + describeType(elem) + "> 是只读视图，不能调用 ." + name + "()");
    }
    if (bulk && ownsResource(elem)) {
        reportError(call, "." + name + "() 按字节复制元素，只能用于不含字符串、对象等受管字段的元素类型，"
                          + describeType(elem) + " 不行；请逐个赋值");
    }
    if (codec && !(elem.kind == SymbolKind::Int && elem.intBits == 8 && elem.pointerLevel == 0)) {
        reportError(call, "." + name + "() 只能用于字节视图 span<byte>，此处为 " + describeType(span));
    }
    if (name == "fill" && argCount == 1) {
        TypeInfo target = elem;
        target.isReadonly = false;
        expectType(call, target, call.args->args[0].get());
    }
    if (name == "copy_from" && argCount == 1) {
        TypeInfo src = evaluateExprType(call.args->args[0].get());
        TypeInfo a = elem, b2 = isSpanType(src) ? spanElemType(src) : src;
        a.isReadonly = b2.isReadonly = false;
        if (!isSpanType(src) || describeType(a) != describeType(b2)) {
            reportError(call, ".copy_from() 需要同样元素类型的 span，实际为 " + describeType(src)
                              + "（vector 与数组可以先调用 .span()）");
        }
    }
}

// ===== 运算符重载 =====
// operator + (rhs: Vec3) 改名为 operator+(Vec3)：同一运算符可以按参数类型重载多个
void SemanticAnalyzer::checkOperatorDecl(MethodDecl& method)
{
    const std::string symbol = method.name->ident.substr(8);
    const std::vector<TypeInfo> params = paramTypesOf(method.params.get());
    const size_t n = params.size();
    const bool binary = symbol == "+" || symbol == "*" || symbol == "/" || symbol == "%";
    bool ok = true;
    if ((binary && n != 1) || (symbol == "-" && n > 1) || (symbol == "[]" && n != 1) || (symbol == "[]=" && n != 2)) {
        const std::string want = symbol == "-" ? "0 个（取负）或 1 个" : symbol == "[]=" ? "2 个（下标和值）" : "1 个";
        reportError(method, "operator " + symbol + " 需要 " + want + "参数，实际为 " + std::to_string(n) + " 个");
        ok = false;
    }
    if (symbol == "[]=" && !method.returnType.isVoid) {
        reportError(method, "operator []= 不返回值");
        ok = false;
    } else if (symbol != "[]=" && method.returnType.isVoid) {
        reportError(method, "operator " + symbol + " 必须返回一个值");
        ok = false;
    }
    std::string name = "operator" + symbol + "(";
    for (size_t i = 0; i < n; ++i) {
        TypeInfo t = params[i];
        t.isReadonly = t.isConst = false;
        name += (i ? ", " : "") + describeType(t);
    }
    method.name->ident = name + ")";
    if (!ok) method.name->ident += "#invalid";
}

// 用户定义的 class 对象或 struct 值（不含字符串、容器、元组、函数值、接口）
bool SemanticAnalyzer::isUserValueOrObject(const TypeInfo& type)
{
    if (type.kind != SymbolKind::Class || isTupleType(type) || isFuncValueType(type) || isInterfaceType(type)) return false;
    if (!classSymbols.count(type.className)) return false;
    return (type.pointerLevel == 0 && structTypeNames.count(type.className)) || type.pointerLevel == 1;
}

bool SemanticAnalyzer::hasOperators(const TypeInfo& type, const std::string& symbol)
{
    const bool isStruct = type.pointerLevel == 0 && structTypeNames.count(type.className) && !isTupleType(type);
    const bool isClass = type.pointerLevel == 1 && type.kind == SymbolKind::Class && !isInterfaceType(type)
                         && !isFuncValueType(type) && !isTupleType(type);
    if (type.kind != SymbolKind::Class || (!isStruct && !isClass) || !classSymbols.count(type.className)) return false;
    const std::string prefix = "operator" + symbol + "(";
    for (const auto& [name, params] : classSymbols[type.className]->methodParamTypes) {
        if (name.starts_with(prefix)) return true;
    }
    return false;
}

// 按实参类型选出重载：先找类型完全相同的，再找唯一一个可以隐式转换的（整数到浮点、子类到父类、nil 到引用）
std::string SemanticAnalyzer::findOperator(const ASTNode& node, const TypeInfo& self, const std::string& symbol,
                                           const std::vector<const Expr*>& args, bool report)
{
    const std::string prefix = "operator" + symbol + "(";
    auto plain = [](TypeInfo t) {
        t.isReadonly = t.isConst = false;
        t.isInferred = false;
        return describeType(t);
    };
    auto numeric = [](const TypeInfo& t) {
        return t.pointerLevel == 0 && (t.kind == SymbolKind::Int || t.kind == SymbolKind::Float || t.isFloat);
    };
    std::vector<std::string> exact, convertible;
    std::vector<std::string> signatures;
    for (const auto& [name, params] : classSymbols[self.className]->methodParamTypes) {
        if (!name.starts_with(prefix) || params.size() != args.size()) continue;
        signatures.push_back(name);
        bool same = true, fits = true;
        for (size_t i = 0; i < args.size(); ++i) {
            const TypeInfo arg = evaluateExprType(args[i]);
            const bool isNil = dynamic_cast<const NilExpr*>(args[i]) != nullptr;
            if (plain(arg) != plain(params[i])) same = false;
            const bool ok = plain(arg) == plain(params[i]) || (numeric(arg) && numeric(params[i]))
                            || (isNil && params[i].pointerLevel > 0)
                            || (arg.kind == SymbolKind::Class && params[i].kind == SymbolKind::Class && arg.pointerLevel == 1
                                && params[i].pointerLevel == 1 && isSubclassOf(arg.className, params[i].className));
            if (!ok) fits = false;
        }
        if (same) exact.push_back(name);
        else if (fits) convertible.push_back(name);
    }
    if (exact.size() == 1) return exact[0];
    if (exact.empty() && convertible.size() == 1) return convertible[0];
    if (!report) return "";
    std::string argText;
    for (size_t i = 0; i < args.size(); ++i) argText += (i ? ", " : "") + plain(evaluateExprType(args[i]));
    std::sort(signatures.begin(), signatures.end());
    std::string list;
    for (const auto& s : signatures) list += "\n    " + s;
    const std::string shown = symbol == "-" && args.empty() ? "-（取负）" : symbol;
    if (exact.size() + convertible.size() > 1) {
        reportError(node, describeType(self) + " 的 operator " + shown + " 有多个重载可以接受 (" + argText
                          + ")，请把实参转换成其中一个的类型：" + list);
    } else if (signatures.empty()) {
        reportError(node, describeType(self) + " 没有接受 " + std::to_string(args.size()) + " 个参数的 operator " + shown);
    } else {
        reportError(node, describeType(self) + " 的 operator " + shown + " 不接受 (" + argText + ")，已有：" + list);
    }
    return "";
}

std::unique_ptr<MethodCallExpr> SemanticAnalyzer::makeOperatorCall(const ASTNode& node, const Expr* self,
                                                                    const std::string& method,
                                                                    const std::vector<const Expr*>& args)
{
    std::vector<std::unique_ptr<Expr>> refs;
    for (const Expr* arg : args) {
        refs.push_back(std::make_unique<ExprRef>(arg));
        refs.back()->scope = currentScope;
    }
    auto argList = std::make_unique<ArgList>(std::move(refs));
    auto target = std::make_unique<ExprRef>(self);
    target->scope = currentScope;
    auto methodName = std::make_unique<IdentExpr>(method);
    auto call = std::make_unique<MethodCallExpr>(std::move(target), std::move(methodName), std::move(argList));
    call->lineno = node.lineno;
    call->column = node.column;
    call->endLine = node.endLine;
    call->endColumn = node.endColumn;
    call->fileId = node.fileId;
    call->scope = currentScope;
    const TypeInfo selfType = evaluateExprType(self);
    if (selfType.pointerLevel == 0) {
        // 值类型的方法可能修改 this：参数需要自己的副本
        if (auto* id = dynamic_cast<const IdentExpr*>(self); id && id->symbol) id->symbol->isAssigned = true;
    }
    const auto& params = classSymbols[selfType.className]->methodParamTypes[method];
    for (size_t i = 0; i < args.size() && i < params.size(); ++i) {
        expectType(node, params[i], const_cast<Expr*>(args[i]));
    }
    return call;
}

// x[i] = v 与 a op= b：成功处理（含报错）时返回 true
bool SemanticAnalyzer::analyzeOperatorAssign(AssignStmt& assign)
{
    if (auto* sub = dynamic_cast<ArraySubscriptExpr*>(assign.name.get())) {
        analyzeExpr(*sub->array);
        const TypeInfo base = evaluateExprType(sub->array.get());
        if (!hasOperators(base, "[]=") && !hasOperators(base, "[]")) {
            // 普通的下标赋值（sub->array 再分析一次没有副作用）；复合赋值还要看元素类型是否重载了运算符
            if (assign.compoundOp.empty()) return false;
            goto compound;
        }
        for (const auto& index : sub->subscript) analyzeExpr(*index);
        analyzeExpr(*assign.expr);
        if (sub->subscript.size() != 1) {
            reportError(*sub, "operator [] 只接受一个下标");
            return true;
        }
        if (!hasOperators(base, "[]=")) {
            reportError(assign, describeType(base) + " 只定义了 operator []（读取），赋值需要 operator []=");
            return true;
        }
        const Expr* value = assign.expr.get();
        if (!assign.compoundOp.empty()) {
            // x[i] op= v：x.operator[]=(i, x.operator[](i) op v)；x 与 i 各求值两次，所以不能含调用
            if (!hasOperators(base, "[]")) {
                reportError(assign, describeType(base) + " 只定义了 operator []=，复合赋值还需要读取用的 operator []");
                return true;
            }
            if (mayRunCode(sub->array.get()) || mayRunCode(sub->subscript[0].get())) {
                reportError(assign, "复合赋值的下标表达式含有调用，会被求值两次；请先存到变量里");
                return true;
            }
            const std::string get = findOperator(assign, base, "[]", { sub->subscript[0].get() }, true);
            if (get.empty()) return true;
            auto current = makeOperatorCall(*sub, sub->array.get(), get, { sub->subscript[0].get() });
            auto rhs = std::make_unique<ExprRef>(assign.expr.get());
            auto combined = std::make_unique<BinaryExpr>(assign.compoundOp[0], std::move(current), std::move(rhs));
            combined->lineno = assign.lineno;
            combined->column = assign.column;
            combined->endLine = assign.endLine;
            combined->endColumn = assign.endColumn;
            combined->fileId = assign.fileId;
            const int errors = errorCount;
            analyzeExpr(*combined); // 元素类型自己重载了运算符时在这里选出
            if (errorCount != errors) return true;
            assign.compoundValue = std::move(combined);
            value = assign.compoundValue.get();
        }
        const std::string method = findOperator(assign, base, "[]=", { sub->subscript[0].get(), value }, true);
        if (!method.empty()) {
            assign.overload = makeOperatorCall(assign, sub->array.get(), method, { sub->subscript[0].get(), value });
        }
        return true;
    }
compound:
    if (assign.compoundOp.empty() || std::string("+-*/%").find(assign.compoundOp) == std::string::npos) return false;
    analyzeTarget(*assign.name, "赋值目标必须是变量、元素或成员");
    const TypeInfo lhs = evaluateExprType(assign.name.get());
    if (!hasOperators(lhs, assign.compoundOp)) {
        if (isUserValueOrObject(lhs)) {
            analyzeExpr(*assign.expr);
            reportError(assign, describeType(lhs) + " 没有定义 operator " + assign.compoundOp);
            return true;
        }
        analyzeExpr(*assign.expr);
        expectType(assign, lhs, assign.expr.get());
        return true;
    }
    analyzeExpr(*assign.expr);
    if (mayRunCode(assign.name.get())) {
        reportError(assign, "复合赋值的左侧含有调用，会被求值两次；请先存到变量里，或写作 a = a " + assign.compoundOp + " b");
        return true;
    }
    const std::string method = findOperator(assign, lhs, assign.compoundOp, { assign.expr.get() }, true);
    if (method.empty()) return true;
    assign.overload = makeOperatorCall(assign, assign.name.get(), method, { assign.expr.get() });
    const TypeInfo result = evaluateExprType(assign.overload.get());
    TypeInfo a = result, b = lhs;
    a.isReadonly = b.isReadonly = a.isConst = b.isConst = false;
    if (describeType(a) != describeType(b)) {
        reportError(assign, "operator " + assign.compoundOp + " 返回 " + describeType(result) + "，不能赋给 "
                            + describeType(lhs) + "（复合赋值要求结果类型与左侧相同）");
    }
    return true;
}

void SemanticAnalyzer::analyzeAddrOf(FuncCallExpr& call)
{
    call.addrOf = true;
    analyzeArgs(call, call.args.get(), nullptr);
    const size_t argCount = call.args ? call.args->args.size() : 0;
    if (argCount != 1) {
        reportError(call, "addr_of 需要 1 个参数，实际为 " + std::to_string(argCount) + " 个");
        return;
    }
    if (unsafeDepth == 0) reportError(call, "addr_of 只能在 unsafe 块中使用");
    Expr* arg = call.args->args[0].get();
    bool lvalue = false;
    if (auto* ident = dynamic_cast<IdentExpr*>(arg)) {
        SymbolInfo* sym = ident->symbol;
        const bool isTypeName = sym && ((classSymbols.count(sym->className) && classSymbols[sym->className] == sym)
                                        || (enumSymbols.count(sym->className) && enumSymbols[sym->className] == sym));
        lvalue = sym && sym->kind != SymbolKind::Function && !isTypeName && !sym->isConst;
        if (lvalue) ident->symbol->isAssigned = true; // 参数也要有自己的栈槽，地址才有意义
    } else if (auto* member = dynamic_cast<MemberAccessExpr*>(arg)) {
        lvalue = !member->symbol;
    } else if (auto* sub = dynamic_cast<ArraySubscriptExpr*>(arg)) {
        lvalue = evaluateExprType(sub->array.get()).kind == SymbolKind::Array;
    }
    if (!lvalue) {
        reportError(*arg, "addr_of 的参数必须是变量、字段或定长数组的元素");
        return;
    }
    const TypeInfo type = evaluateExprType(arg);
    const bool scalar = type.pointerLevel == 0
                        && (type.kind == SymbolKind::Int || type.kind == SymbolKind::Float
                            || type.isFloat || isRawPtrType(type) || isCFuncType(type)
                            || (type.kind == SymbolKind::Enum && !isTaggedEnumType(type)));
    const bool aggregate = type.pointerLevel == 0
                           && ((type.kind == SymbolKind::Class && structTypeNames.count(type.className) && !isTupleType(type))
                               || type.kind == SymbolKind::Array);
    if (!scalar && !aggregate) {
        std::string hint = isStringType(type) || isContainerType(type) || isSpanType(type)
            ? "；需要数据的地址请用 .raw_ptr()（span）或 vlang 运行时函数"
            : "；对象请直接把引用传给 C";
        reportError(*arg, "addr_of 只能用于值类型（标量、struct、定长数组），" + describeType(type) + " 不是" + hint);
    }
}

void SemanticAnalyzer::analyzeCall(FuncCallExpr& call)
{
    if (gToolRefs) gToolRefs->push_back(call.name.get());
    const std::string& name = call.name->ident;
    call.name->scope = currentScope;
    SymbolInfo* function = currentScope->lookup(name);
    if (isGenericFunc(function)) {
        if (!normalizeCall(call, call.args, function->funcDef->params.get(), name)) return;
        call.name->symbol = analyzeGenericCall(call, name, *function, call.args.get(), call.typeArgs);
        return;
    }
    if (!call.typeArgs.empty()) {
        analyzeArgs(call, call.args.get(), nullptr);
        reportError(call, name + " 不是泛型函数，不能给出类型实参");
        return;
    }
    if (!function && name == "addr_of") {
        analyzeAddrOf(call);
        return;
    }
    if (function && function->kind == SymbolKind::Function) {
        call.name->symbol = function;
        if (!normalizeCall(call, call.args, function->funcDef ? function->funcDef->params.get() : nullptr, name)) return;
        analyzeFunctionCall(call, *function, name, call.args.get());
        return;
    }
    if (function && function->kind == SymbolKind::Class && structTypeNames.count(function->className)
        && classSymbols.count(function->className) && classSymbols[function->className] == function) {
        call.name->symbol = function;
        const size_t argCount = call.args ? call.args->args.size() : 0;
        analyzeArgs(call, call.args.get(), nullptr);
        if (argCount > 0) {
            reportError(call, "struct/union 构造必须使用具名字段，例如 " + name + "(field: value)");
        }
        return;
    }
    if (function && function->kind == SymbolKind::Enum
        && enumSymbols.count(function->className) && enumSymbols[function->className] == function) {
        call.name->symbol = function;
        analyzeArgs(call, call.args.get(), nullptr);
        const size_t argCount = call.args ? call.args->args.size() : 0;
        if (argCount != 1) {
            reportError(call, "枚举转换 " + name + "(...) 需要 1 个整数参数，实际为 " + std::to_string(argCount) + " 个");
        } else {
            TypeInfo argTy = evaluateExprType(call.args->args[0].get());
            if (argTy.kind != SymbolKind::Int && argTy.kind != SymbolKind::Enum) {
                reportError(call, "枚举转换 " + name + "(...) 需要整数参数，实际为 " + describeType(argTy));
            }
        }
        return;
    }
    if (!function) {
        analyzeArgs(call, call.args.get(), nullptr);
        reportError(call, "函数未声明：" + name + replacementHint(name));
        return;
    }
    analyzeExpr(*call.name); // 存放函数值的变量
    analyzeValueCall(call, evaluateExprType(call.name.get()), call.args.get());
}

// ===== 泛型函数 =====

bool SemanticAnalyzer::isGenericFunc(const SymbolInfo* symbol)
{
    return symbol && symbol->kind == SymbolKind::Function && symbol->funcDef && !symbol->funcDef->typeParams.empty();
}

// 从实参类型推断类型参数：在形参类型里找到类型参数出现的位置
void SemanticAnalyzer::unifyType(const TypeInfo& pattern, const TypeInfo& actual, const std::set<std::string>& params,
                                 std::map<std::string, TypeInfo>& bound)
{
    if (pattern.kind == SymbolKind::Class && pattern.typeParams.empty() && params.count(pattern.className)) {
        if (bound.count(pattern.className) || actual.kind == SymbolKind::Invalid) return;
        TypeInfo value = actual;
        value.isConst = value.isReadonly = false;
        value.isInferred = false;
        if (value.className == "nil") return; // nil 不能确定类型
        bound.emplace(pattern.className, value);
        return;
    }
    // 函数值类型（func(A) -> R）与多返回值元组：typeParams[0] 为返回类型，后续为参数类型
    if (isFuncValueType(pattern) || isTupleType(pattern)) {
        if (isFuncValueType(pattern) != isFuncValueType(actual) || isTupleType(pattern) != isTupleType(actual)) return;
        if (pattern.typeParams.size() != actual.typeParams.size()) return;
        for (size_t i = 0; i < pattern.typeParams.size(); ++i) {
            unifyType(pattern.typeParams[i], actual.typeParams[i], params, bound);
        }
        return;
    }
    // 形参是泛型类型的实例（Stack<T>），实参是已实例化的类型（Stack<int>）
    if (pattern.kind == SymbolKind::Class && !pattern.typeParams.empty() && actual.kind == SymbolKind::Class) {
        auto inst = classInstanceArgs.find(actual.className);
        SymbolInfo* templ = moduleScope->lookup(pattern.className);
        const ClassDecl* decl = !templ ? nullptr : templ->genericClass ? templ->genericClass : templ->instanceOf;
        if (inst == classInstanceArgs.end() || !decl || inst->second.first != decl) return;
        for (size_t i = 0; i < pattern.typeParams.size() && i < inst->second.second.size(); ++i) {
            unifyType(pattern.typeParams[i], inst->second.second[i], params, bound);
        }
        return;
    }
    if (pattern.typeParams.size() != actual.typeParams.size()) return;
    if (pattern.kind != actual.kind && !(pattern.kind == SymbolKind::Class && actual.kind == SymbolKind::Class)) return;
    for (size_t i = 0; i < pattern.typeParams.size(); ++i) unifyType(pattern.typeParams[i], actual.typeParams[i], params, bound);
}

SymbolInfo* SemanticAnalyzer::analyzeGenericCall(const ASTNode& call, const std::string& name, SymbolInfo& generic,
                                                 ArgList* args, std::vector<TypeInfo>& explicitArgs)
{
    const Func& tmpl = *generic.funcDef;
    const size_t argCount = args ? args->args.size() : 0;
    const size_t paramCount = tmpl.params ? tmpl.params->params.size() : 0;
    std::vector<TypeInfo> argTypes;
    for (size_t i = 0; i < argCount; ++i) {
        analyzeExpr(*args->args[i]);
        argTypes.push_back(evaluateExprType(args->args[i].get()));
    }
    if (argCount != paramCount) {
        reportError(call, "函数调用参数数量不匹配：" + name + " 调用需要" + std::to_string(paramCount)
                          + "个参数，但调用时传入" + std::to_string(argCount) + "个参数");
        return nullptr;
    }
    if (explicitArgs.size() > tmpl.typeParams.size()) {
        reportError(call, name + " 只有 " + std::to_string(tmpl.typeParams.size()) + " 个类型参数，实际给出 "
                          + std::to_string(explicitArgs.size()) + " 个");
        return nullptr;
    }
    std::set<std::string> params;
    std::map<std::string, TypeInfo> bound;
    for (const auto& p : tmpl.typeParams) params.insert(p.className);
    for (size_t i = 0; i < explicitArgs.size(); ++i) {
        resolveType(call, explicitArgs[i]);
        bound[tmpl.typeParams[i].className] = explicitArgs[i];
    }
    {
        // 形参类型中的名字属于模板所在的源文件
        Scope* saved = std::exchange(moduleScope, tmpl.scope);
        for (size_t i = 0; i < paramCount; ++i) unifyType(tmpl.params->params[i]->type, argTypes[i], params, bound);
        moduleScope = saved;
    }
    std::vector<TypeInfo> typeArgs;
    for (const auto& p : tmpl.typeParams) {
        auto it = bound.find(p.className);
        if (it == bound.end()) {
            reportError(call, "无法从实参推断 " + name + " 的类型参数 " + p.className + "，请显式写出，例如 "
                              + name + "<int>(...)");
            return nullptr;
        }
        if (it->second.isVoid) {
            reportError(call, "类型参数 " + p.className + " 不能是 void");
            return nullptr;
        }
        typeArgs.push_back(it->second);
    }
    if (!checkConstraints({ &call, name, tmpl.typeParams, typeArgs, tmpl.scope })) return nullptr;
    SymbolInfo* instance = instantiateFunc(call, generic, typeArgs);
    if (!instance) return nullptr;
    for (size_t i = 0; i < argCount; ++i) expectType(call, instance->paramTypes[i], args->args[i].get());
    return instance;
}

// 实例的作用域：所属源文件顶层作用域的子作用域，其中登记类型参数的别名
Scope* SemanticAnalyzer::createInstanceScope(Scope* parent, const std::vector<TypeInfo>& params, const std::vector<TypeInfo>& args)
{
    Scope* scope = parent->createChild();
    moduleAliases[scope] = moduleAliases[parent];
    bareEnumHints[scope] = bareEnumHints[parent];
    for (size_t i = 0; i < params.size() && i < args.size(); ++i) {
        SymbolInfo alias(SymbolKind::TypeAlias, params[i].className);
        alias.returnType = args[i];
        scope->declare(params[i].className, alias);
    }
    return scope;
}

static std::string instanceName(const std::string& name, const std::vector<TypeInfo>& args)
{
    std::string out = name + "<";
    for (size_t i = 0; i < args.size(); ++i) out += (i ? ", " : "") + describeType(args[i]);
    return out + ">";
}

SymbolInfo* SemanticAnalyzer::instantiateFunc(const ASTNode& node, SymbolInfo& generic, const std::vector<TypeInfo>& typeArgs)
{
    const Func& tmpl = *generic.funcDef;
    const std::string desc = instanceName(tmpl.name->ident, typeArgs);
    const std::string key = std::to_string(reinterpret_cast<uintptr_t>(&tmpl)) + ":" + desc;
    if (auto it = funcInstances.find(key); it != funcInstances.end()) return it->second;
    if (pendingInstances.size() > 2000) {
        reportError(node, "泛型实例过多（可能是无限递归的实例化）：" + desc);
        return nullptr;
    }
    std::unique_ptr<Program> parsed = parseSnippet(tmpl.fileId, paddedSourceRange(tmpl.fileId, tmpl.lineno, tmpl.column,
                                                                                    tmpl.declEndLine, tmpl.declEndColumn));
    if (!parsed || parsed->functions.size() != 1) {
        reportError(node, "无法实例化 " + desc);
        return nullptr;
    }
    std::unique_ptr<Func> func = std::move(parsed->functions[0]);
    func->typeParams.clear();
    func->name->ident = desc;
    Program* module = genericModules[&tmpl];
    Scope* scope = createInstanceScope(tmpl.scope, tmpl.typeParams, typeArgs);
    func->scope = scope;
    SymbolInfo info{ desc, *func };
    info.llvmName = (generic.llvmName.empty() ? "vl." + tmpl.name->ident : generic.llvmName)
                    + desc.substr(tmpl.name->ident.size());
    scope->declare(desc, info);
    SymbolInfo* symbol = scope->lookupLocal(desc);
    funcInstances[key] = symbol;

    // 立即解析签名，调用方需要参数和返回类型；函数体稍后分析
    Scope* savedModule = moduleScope;
    Scope* savedCurrent = currentScope;
    const int savedFile = currentFileId;
    moduleScope = currentScope = scope;
    currentFileId = tmpl.fileId;
    pushErrorContext(node.fileId, node.lineno, node.column, "在此处实例化 " + desc);
    resolveParams(func->params.get());
    resolveType(*func, func->returnType, true);
    popErrorContext();
    moduleScope = savedModule;
    currentScope = savedCurrent;
    currentFileId = savedFile;
    symbol->paramTypes = paramTypesOf(func->params.get());
    symbol->returnType = func->returnType;
    pendingInstances.push_back({ std::move(func), module, scope, node.fileId, node.lineno, node.column });
    return symbol;
}

bool SemanticAnalyzer::checkConstraints(const ConstraintCheck& check)
{
    bool ok = true;
    for (size_t i = 0; i < check.params.size() && i < check.args.size(); ++i) {
        if (check.params[i].typeParams.empty()) continue;
        TypeInfo constraint = check.params[i].typeParams[0];
        Scope* savedModule = std::exchange(moduleScope, check.scope);
        Scope* savedCurrent = std::exchange(currentScope, check.scope);
        resolveType(*check.node, constraint);
        moduleScope = savedModule;
        currentScope = savedCurrent;
        if (!isInterfaceType(constraint)) {
            reportError(*check.node, "类型参数 " + check.params[i].className + " 的约束必须是接口，"
                                     + describeType(constraint) + " 不是接口");
            ok = false;
            continue;
        }
        const TypeInfo& arg = check.args[i];
        const bool isClass = arg.kind == SymbolKind::Class && !isTupleType(arg) && !isFuncValueType(arg)
                             && (arg.pointerLevel == 1 || structTypeNames.count(arg.className));
        if (!isClass || !implementsInterface(arg.className, constraint.className)) {
            reportError(*check.node, check.name + " 的类型参数 " + check.params[i].className + " 要求实现接口 "
                                     + describeType(constraint) + "，" + describeType(arg) + " 没有声明 implements "
                                     + describeType(constraint));
            ok = false;
        }
    }
    return ok;
}

std::string SemanticAnalyzer::instantiateClass(const ASTNode& node, const ClassDecl& tmpl, const std::vector<TypeInfo>& typeArgs)
{
    const std::string& templName = tmpl.name->ident; // 带模块前缀的唯一名称
    const size_t dot = templName.rfind('.');
    const std::string shortName = dot == std::string::npos ? templName : templName.substr(dot + 1);
    const std::string desc = instanceName(templName, typeArgs);
    if (auto it = classInstanceNames.find(desc); it != classInstanceNames.end()) return it->second;
    {
        ConstraintCheck check{ &node, templName, tmpl.typeParams, typeArgs, tmpl.scope };
        if (!classesRegistered) {
            deferredConstraints.push_back(std::move(check));
        } else if (!checkConstraints(check)) {
            return "";
        }
    }
    if (classInstances.size() > 2000) {
        reportError(node, "泛型实例过多（可能是无限递归的实例化）：" + desc);
        return "";
    }
    std::unique_ptr<Program> parsed = parseSnippet(tmpl.fileId, paddedSourceRange(tmpl.fileId, tmpl.lineno, tmpl.column,
                                                                                    tmpl.declEndLine, tmpl.declEndColumn));
    if (!parsed || parsed->classes.size() != 1) {
        reportError(node, "无法实例化 " + desc);
        return "";
    }
    std::unique_ptr<ClassDecl> cls = std::move(parsed->classes[0]);
    cls->typeParams.clear();
    cls->name->ident = desc;
    cls->isPacked = tmpl.isPacked;
    cls->customAlign = tmpl.customAlign;
    Scope* scope = createInstanceScope(tmpl.scope, tmpl.typeParams, typeArgs);
    cls->scope = scope;
    // 类体中直接写类名（不带类型实参）指的就是这个实例
    SymbolInfo self{ SymbolKind::Class, desc };
    self.instanceOf = &tmpl;
    scope->declare(shortName, self);
    classInstanceNames[desc] = desc;
    classInstanceArgs[desc] = { &tmpl, typeArgs };
    if (cls->isStruct) {
        structTypeNames.insert(desc);
        if (cls->isUnion) unionTypeNames.insert(desc);
        if (cls->isPacked) structPackedMap[desc] = true;
        if (cls->customAlign > 0) structAlignMap[desc] = cls->customAlign;
    }
    classSymbols[desc] = scope->lookupLocal(shortName);
    classDecls[desc] = cls.get();
    ClassDecl* decl = cls.get();
    classInstances.push_back({ std::move(cls), genericClassModules[&tmpl], node.fileId, node.lineno, node.column });

    Scope* savedModule = moduleScope;
    Scope* savedCurrent = currentScope;
    const int savedFile = currentFileId;
    moduleScope = currentScope = scope;
    currentFileId = tmpl.fileId;
    pushErrorContext(node.fileId, node.lineno, node.column, "在此处实例化 " + desc);
    if (decl->baseClass) {
        const std::string base = resolveBaseClass(*decl);
        if (!base.empty()) {
            classBases[desc] = base;
            classChildren[base].push_back(desc);
        }
    }
    if (classesRegistered) {
        registerClassOnce(*decl);
        checkClassLayouts({ decl });
    }
    popErrorContext();
    moduleScope = savedModule;
    currentScope = savedCurrent;
    currentFileId = savedFile;
    return desc;
}

// 分析实例的代码体（其中可能产生新的实例），完成后交给所属源文件生成代码
void SemanticAnalyzer::analyzeInstances()
{
    bool progress = true;
    while (progress) {
        progress = false;
        for (size_t i = 0; i < classInstances.size(); ++i) {
            if (classInstances[i].analyzed) continue;
            classInstances[i].analyzed = progress = true;
            ClassDecl& cls = *classInstances[i].cls;
            enterModule(*classInstances[i].module);
            moduleScope = currentScope = cls.scope;
            pushErrorContext(classInstances[i].callFile, classInstances[i].callLine, classInstances[i].callColumn,
                             "在此处实例化 " + cls.name->ident);
            analyzeClass(cls);
            popErrorContext();
        }
        for (size_t i = 0; i < pendingInstances.size(); ++i) {
            FuncInstance& inst = pendingInstances[i];
            if (!inst.module) continue;
            progress = true;
            enterModule(*inst.module);
            moduleScope = currentScope = inst.scope;
            pushErrorContext(inst.callFile, inst.callLine, inst.callColumn, "在此处实例化 " + inst.func->name->ident);
            analyzeFunc(*pendingInstances[i].func);
            popErrorContext();
            pendingInstances[i].module->functions.push_back(std::move(pendingInstances[i].func));
            pendingInstances[i].module = nullptr;
        }
    }
    for (auto& inst : classInstances) inst.module->classes.push_back(std::move(inst.cls));
    pendingInstances.clear();
    classInstances.clear();
}

void SemanticAnalyzer::analyzeFunctionCall(const ASTNode& node, SymbolInfo& function, const std::string& name, const ArgList* args)
{
    analyzeArgs(node, args, &function.paramTypes);
    size_t argCount = args ? args->args.size() : 0;
    if (function.isVariadic ? (argCount < function.paramTypes.size()) : (argCount != function.paramTypes.size())) {
        reportError(node, "函数调用参数数量不匹配：" + name + " 调用需要" + (function.isVariadic ? "至少" : "")
                          + std::to_string(function.paramTypes.size())
                          + "个参数，但调用时传入" + std::to_string(argCount) + "个参数");
    }
    if (function.funcDef) callSites.push_back({ captureFrames, function.funcDef });
    if (function.funcDef) checkFeatureCall(node, *function.funcDef, name);
    if (function.funcDef && function.funcDef->isAsync && !allowAsyncCall) {
        reportError(node, name + " 是 async 函数，只能在 async 函数或 async { ... } 里用 await " + name + "(...) 调用");
    }
    if (auto need = archFnNeeds.find(function.llvmName); need != archFnNeeds.end()) {
        const auto& [feature, arch] = need->second;
        if (getComptimeValue("arch") != arch) {
            reportError(node, name + " 只能在 " + arch + " 上用；请放进 @if (arch == \"" + arch + "\") { ... }");
        } else if (unsafeDepth == 0 && !availableFeatures().count(feature)) {
            reportError(node, "调用 " + name + " 需要 CPU 支持 " + feature + "：请放进 if (cpu.has(\"" + feature
                              + "\")) { ... }，或在标了 @target_feature(\"" + feature + "\") 的函数里调用");
        }
    }
}

void SemanticAnalyzer::analyzeValueCall(const ASTNode& node, const TypeInfo& type, const ArgList* args)
{
    if (!isFuncValueType(type) && !isCFuncType(type)) {
        analyzeArgs(node, args, nullptr);
        if (!hasError) reportError(node, "不是函数，无法调用：" + describeType(type));
        return;
    }
    const std::vector<TypeInfo> params(type.typeParams.begin() + 1, type.typeParams.end());
    analyzeArgs(node, args, &params);
    const size_t argCount = args ? args->args.size() : 0;
    if (argCount != params.size()) {
        reportError(node, "函数值调用参数数量不匹配：" + describeType(type) + " 需要" + std::to_string(params.size())
                          + "个参数，但调用时传入" + std::to_string(argCount) + "个参数");
    }
}

SymbolInfo* SemanticAnalyzer::moduleMember(const Expr* target, const std::string& member)
{
    auto* ident = dynamic_cast<const IdentExpr*>(target);
    if (!ident) return nullptr;
    // 同名的局部变量优先
    SymbolInfo* variable = currentScope->lookup(ident->ident);
    if (variable && variable->kind != SymbolKind::Program && variable->kind != SymbolKind::Function
        && findSymbolScope(ident->ident) != moduleScope) return nullptr;
    SymbolInfo* symbol = moduleScope->lookup(ident->ident + "." + member);
    if (symbol) checkPub(*ident, ident->ident + "." + member);
    return symbol;
}

// target 是已导入的模块但没有该成员时报错
bool SemanticAnalyzer::reportUnknownMember(const ASTNode& node, const Expr* target, const std::string& member)
{
    auto* ident = dynamic_cast<const IdentExpr*>(target);
    if (!ident || currentScope->lookup(ident->ident) || !moduleAliases[moduleScope].count(ident->ident)) return false;
    const std::string name = ident->ident + "." + member;
    auto bit = bareEnumHints[moduleScope].find(name);
    if (bit != bareEnumHints[moduleScope].end()) {
        reportErrorWithFixIt(node, "语义分析",
                             "枚举成员需要加上枚举类型名，请写作 " + bit->second, bit->second);
        return true;
    }
    reportError(node, "模块 " + ident->ident + " 中没有 " + member + replacementHint(name));
    return true;
}

// 内置类型的方法与允许的参数数量范围 [min, max]
static const std::map<std::string, std::pair<size_t, size_t>>* builtinMethods(SymbolKind kind, std::string& typeName)
{
    using Methods = std::map<std::string, std::pair<size_t, size_t>>;
    static const Methods vectorMethods{
        {"push", {1, 1}}, {"pop", {0, 0}}, {"get", {1, 1}}, {"set", {2, 2}}, {"len", {0, 0}},
        {"cap", {0, 0}}, {"empty", {0, 0}}, {"reserve", {1, 1}}, {"resize", {1, 2}}, {"clear", {0, 0}},
        {"front", {0, 0}}, {"back", {0, 0}}, {"insert", {2, 2}}, {"erase", {1, 1}}, {"span", {0, 2}}
    };
    static const Methods mapMethods{
        {"set", {2, 2}}, {"get", {1, 1}}, {"contains", {1, 1}}, {"erase", {1, 1}}, {"len", {0, 0}},
        {"empty", {0, 0}}, {"reserve", {1, 1}}, {"clear", {0, 0}}, {"keys", {0, 0}}
    };
    static const Methods dequeMethods{
        {"push_front", {1, 1}}, {"push_back", {1, 1}}, {"pop_front", {0, 0}}, {"pop_back", {0, 0}},
        {"get", {1, 1}}, {"set", {2, 2}}, {"front", {0, 0}}, {"back", {0, 0}}, {"len", {0, 0}},
        {"cap", {0, 0}}, {"empty", {0, 0}}, {"reserve", {1, 1}}, {"resize", {1, 2}}, {"clear", {0, 0}}
    };
    static const Methods queueMethods{
        {"push", {1, 1}}, {"pop", {0, 0}}, {"front", {0, 0}}, {"back", {0, 0}}, {"len", {0, 0}},
        {"cap", {0, 0}}, {"empty", {0, 0}}, {"reserve", {1, 1}}, {"clear", {0, 0}}
    };
    static const Methods channelMethods{
        {"send", {1, 1}}, {"recv", {0, 0}}, {"len", {0, 0}}, {"cap", {0, 0}}, {"empty", {0, 0}},
        {"close", {0, 0}}, {"closed", {0, 0}}
    };
    static const Methods stringMethods{
        {"substr", {2, 2}}, {"find", {1, 1}}, {"char_at", {1, 1}}, {"to_upper", {0, 0}}, {"to_lower", {0, 0}},
        {"replace", {2, 2}}, {"contains", {1, 1}}, {"len", {0, 0}}, {"trim", {0, 0}}, {"split", {1, 1}}, {"bytes", {0, 0}}
    };
    static const Methods weakMethods{ {"get", {0, 0}} };
    static const Methods arrayMethods{
        {"len", {0, 0}}, {"span", {0, 2}}
    };
    static const Methods spanMethods{
        {"len", {0, 0}}, {"empty", {0, 0}}, {"span", {0, 2}}, {"raw_ptr", {0, 0}},
        {"fill", {1, 1}}, {"copy_from", {1, 1}},
        {"read_u16", {1, 1}}, {"read_i16", {1, 1}}, {"read_u32", {1, 1}}, {"read_i32", {1, 1}},
        {"read_u64", {1, 1}}, {"read_i64", {1, 1}},
        {"write_u16", {2, 2}}, {"write_i16", {2, 2}}, {"write_u32", {2, 2}}, {"write_i32", {2, 2}},
        {"write_u64", {2, 2}}, {"write_i64", {2, 2}}
    };
    static const Methods rawPtrMethods{
        {"addr", {0, 0}}, {"offset", {1, 1}}, {"add_bytes", {1, 1}},
        {"read", {0, 0}}, {"write", {1, 1}}, {"volatile_read", {0, 0}}, {"volatile_write", {1, 1}},
        {"as_span", {1, 2}}
    };
    switch (kind) {
    case SymbolKind::Array:   typeName = "array";   return &arrayMethods;
    case SymbolKind::Span:    typeName = "span";    return &spanMethods;
    case SymbolKind::RawPtr:  typeName = "rawptr";  return &rawPtrMethods;
    case SymbolKind::Weak:    typeName = "weak";    return &weakMethods;
    case SymbolKind::Vector:  typeName = "vector";  return &vectorMethods;
    case SymbolKind::Map:     typeName = "map";     return &mapMethods;
    case SymbolKind::Deque:   typeName = "deque";   return &dequeMethods;
    case SymbolKind::Queue:   typeName = "queue";   return &queueMethods;
    case SymbolKind::Channel: typeName = "channel"; return &channelMethods;
    case SymbolKind::String:  typeName = "string";  return &stringMethods;
    default: return nullptr;
    }
}

std::vector<std::string> builtinMethodNames(const TypeInfo& type)
{
    std::vector<std::string> names;
    std::string typeName;
    if (const auto* methods = type.pointerLevel == 0 ? builtinMethods(type.kind, typeName) : nullptr) {
        for (const auto& [name, arity] : *methods) names.push_back(name);
    }
    return names;
}

// 同步类型的方法：参数个数、参数类型，以及 atomic 的内存序
void SemanticAnalyzer::analyzeSyncMethod(MethodCallExpr& call, const TypeInfo& type)
{
    const std::string& kind = type.className;
    const std::string& name = call.method->ident;
    const size_t argCount = call.args ? call.args->args.size() : 0;
    const auto arg = [&](size_t i) { return call.args->args[i].get(); };
    const TypeInfo intType{ SymbolKind::Int, {}, 0 };

    // 方法名 → (值参数个数, 是否允许追加内存序)
    struct Shape { size_t values; bool order; };
    static const std::map<std::string, std::map<std::string, Shape>> tables{
        { "atomic", { { "load", { 0, true } }, { "store", { 1, true } }, { "exchange", { 1, true } },
                      { "compare_exchange", { 2, true } }, { "fetch_add", { 1, true } }, { "fetch_sub", { 1, true } },
                      { "fetch_and", { 1, true } }, { "fetch_or", { 1, true } }, { "fetch_xor", { 1, true } } } },
        { "mutex", { { "lock", { 0, false } }, { "unlock", { 0, false } }, { "try_lock", { 0, false } },
                     { "get", { 0, false } }, { "set", { 1, false } } } },
        { "rwlock", { { "lock", { 0, false } }, { "unlock", { 0, false } }, { "try_lock", { 0, false } },
                      { "lock_shared", { 0, false } }, { "unlock_shared", { 0, false } },
                      { "try_lock_shared", { 0, false } }, { "get", { 0, false } }, { "set", { 1, false } } } },
        { "condvar", { { "wait", { 1, false } }, { "wait_for", { 2, false } }, { "notify_one", { 0, false } },
                       { "notify_all", { 0, false } } } },
        { "once", { { "call", { 1, false } }, { "done", { 0, false } } } },
        { "cancel_token", { { "cancel", { 0, false } }, { "cancelled", { 0, false } }, { "done", { 0, false } },
                            { "cancel_after", { 1, false } } } },
        { "job", { { "run", { 0, false } } } },
    };
    const auto& table = tables.at(kind);
    auto it = table.find(name);
    if (it == table.end()) {
        std::vector<std::string> names;
        for (const auto& kv : table) names.push_back(kv.first);
        const std::string sug = bestSuggestion(name, names);
        if (!sug.empty()) {
            reportErrorWithFixIt(*call.method, "语义分析", kind + " 不存在方法：" + name + "（您是否想写 '" + sug + "'？）", sug);
        } else {
            reportError(*call.method, kind + " 不存在方法：" + name);
        }
        return;
    }
    const Shape shape = it->second;
    // memory_order.X 不是普通的值，只在这里按名字识别
    for (size_t i = 0; i < std::min(argCount, shape.values); ++i) analyzeExpr(*arg(i));
    if (argCount < shape.values || argCount > shape.values + (shape.order ? 1 : 0)) {
        reportError(call, kind + "." + name + " 参数数量不匹配：期望 " + std::to_string(shape.values)
                          + (shape.order ? " 个（可再加一个 memory_order）" : " 个") + "，实际为 " + std::to_string(argCount) + " 个");
        return;
    }

    if (kind == "atomic") {
        const TypeInfo& value = type.typeParams[0];
        if (value.intBits == 1 && name != "load" && name != "store" && name != "exchange" && name != "compare_exchange") {
            reportError(call, "atomic<bool> 不支持 " + name + "，只有 load、store、exchange、compare_exchange");
        }
        for (size_t i = 0; i < shape.values; ++i) expectType(call, value, arg(i));
        if (argCount > shape.values) {
            // 内存序必须直接写 memory_order.X，代码生成时据此选择指令
            auto* member = dynamic_cast<MemberAccessExpr*>(arg(shape.values));
            auto* owner = member ? dynamic_cast<IdentExpr*>(member->target.get()) : nullptr;
            if (!owner || owner->ident != "memory_order") {
                reportError(*arg(shape.values), "内存序必须直接写成 memory_order.relaxed / acquire / release / acq_rel / seq_cst");
                return;
            }
            const std::string& order = member->member->ident;
            static const std::set<std::string> orders{ "relaxed", "acquire", "release", "acq_rel", "seq_cst" };
            if (!orders.count(order)) {
                reportError(*arg(shape.values), "不存在 memory_order." + order + "；可选 relaxed、acquire、release、acq_rel、seq_cst");
                return;
            }
            const bool readOnly = name == "load", writeOnly = name == "store";
            if ((readOnly && (order == "release" || order == "acq_rel"))
                || (writeOnly && (order == "acquire" || order == "acq_rel"))) {
                reportError(*arg(shape.values), "atomic." + name + " 不能使用 memory_order." + order
                                                + (readOnly ? "：load 只能是 relaxed、acquire 或 seq_cst" : "：store 只能是 relaxed、release 或 seq_cst"));
            }
        }
        return;
    }
    if ((name == "get" || name == "set") && type.typeParams.empty()) {
        reportError(call, kind + " 没有保护任何值，不能 " + name + "()；需要保护值时写 " + kind + "<T>");
        return;
    }
    if (name == "set") expectType(call, type.typeParams[0], arg(0));
    if (kind == "condvar" && argCount > 0) {
        TypeInfo mutexType = evaluateExprType(arg(0));
        if (!isSyncType(mutexType) || mutexType.className != "mutex") {
            reportError(*arg(0), "condvar." + name + " 需要一个 mutex，实际为 " + describeType(mutexType));
        }
        if (name == "wait_for") expectType(call, intType, arg(1));
    }
    if (kind == "once" && name == "call") {
        TypeInfo fn = evaluateExprType(arg(0));
        if (!isFuncValueType(fn) || fn.typeParams.size() != 1) {
            reportError(*arg(0), "once.call 需要一个不带参数的函数，例如 once.call(func() { ... })");
        }
    }
    if (kind == "cancel_token" && name == "cancel_after") expectType(call, intType, arg(0));
}

void SemanticAnalyzer::analyzeMethodCall(MethodCallExpr& call)
{
    if (gToolRefs) gToolRefs->push_back(&call);
    // std.parallel_*(..., on: ex)：换成 std.parallel_*_on(ex, ...)，帮手任务交给 ex
    if (auto* module = dynamic_cast<IdentExpr*>(call.target.get()); module && module->ident == "std" && call.args
        && (call.method->ident == "parallel_for" || call.method->ident == "parallel_chunks" || call.method->ident == "parallel_reduce")) {
        auto& names = call.args->names;
        for (size_t i = 0; i < names.size(); ++i) {
            if (names[i] != "on") continue;
            std::unique_ptr<Expr> on = std::move(call.args->args[i]);
            call.args->args.erase(call.args->args.begin() + static_cast<long>(i));
            names.erase(names.begin() + static_cast<long>(i));
            call.args->args.insert(call.args->args.begin(), std::move(on));
            names.insert(names.begin(), "");
            if (std::all_of(names.begin(), names.end(), [](const std::string& n) { return n.empty(); })) names.clear();
            call.method->ident += "_on";
            break;
        }
    }
    const std::string name = call.method->ident;
    if (unsafeDepth == 0 && call.args && !call.args->args.empty()
        && (name == "parallel_for" || name == "parallel_chunks" || name == "parallel_reduce"
            || name == "parallel_for_on" || name == "parallel_chunks_on" || name == "parallel_reduce_on")) {
        auto* module = dynamic_cast<IdentExpr*>(call.target.get());
        if (module && module->ident == "std") parallelLambda = dynamic_cast<LambdaExpr*>(call.args->args.back().get());
    }
    // 模块中的函数或枚举转换（如 std.rand()、utils.trim(s)、os.Kind(2)）
    if (SymbolInfo* function = moduleMember(call.target.get(), name); function && isGenericFunc(function)) {
        if (!normalizeCall(call, call.args, function->funcDef->params.get(),
                           static_cast<IdentExpr*>(call.target.get())->ident + "." + name)) return;
        call.function = analyzeGenericCall(call, static_cast<IdentExpr*>(call.target.get())->ident + "." + name,
                                           *function, call.args.get(), call.typeArgs);
        return;
    }
    if (!call.typeArgs.empty()) {
        analyzeArgs(call, call.args.get(), nullptr);
        reportError(call, name + " 不是泛型函数，不能给出类型实参");
        return;
    }
    if (SymbolInfo* function = moduleMember(call.target.get(), name)) {
        if (function->kind == SymbolKind::Function && function->llvmName == "vlang_cpu_has") analyzeCpuHas(call);
        if (function->kind == SymbolKind::Function) {
            call.function = function;
            const std::string qualified = static_cast<IdentExpr*>(call.target.get())->ident + "." + name;
            if (!normalizeCall(call, call.args, function->funcDef ? function->funcDef->params.get() : nullptr, qualified)) return;
            analyzeFunctionCall(call, *function, qualified, call.args.get());
        } else if (function->kind == SymbolKind::Class && structTypeNames.count(function->className)) {
            call.function = function;
            const size_t argCount = call.args ? call.args->args.size() : 0;
            analyzeArgs(call, call.args.get(), nullptr);
            if (argCount > 0) {
                reportError(call, "struct/union 构造必须使用具名字段，例如 " + name + "(field: value)");
            }
        } else if (function->kind == SymbolKind::Enum && !function->isConst) {
            call.function = function;
            analyzeArgs(call, call.args.get(), nullptr);
            const size_t argCount = call.args ? call.args->args.size() : 0;
            if (argCount != 1) {
                reportError(call, "枚举转换 " + function->className + "(...) 需要 1 个整数参数，实际为 " + std::to_string(argCount) + " 个");
            } else {
                TypeInfo argTy = evaluateExprType(call.args->args[0].get());
                if (argTy.kind != SymbolKind::Int && argTy.kind != SymbolKind::Enum) {
                    reportError(call, "枚举转换 " + function->className + "(...) 需要整数参数，实际为 " + describeType(argTy));
                }
            }
        } else {
            reportError(call, "不是函数，无法调用：" + name);
        }
        return;
    }
    if (reportUnknownMember(call, call.target.get(), name)) return;

    analyzeExpr(*call.target);
    if (name == "len") parallelRead(call.target.get());
    TypeInfo targetType = evaluateExprType(call.target.get());
    if (targetType.kind == SymbolKind::Class && targetType.pointerLevel == 0) {
        if (auto* id = dynamic_cast<IdentExpr*>(call.target.get()); id && id->symbol) {
            id->symbol->isAssigned = true; // 值类型方法可能修改 this，参数需使用局部副本
        }
    }
    size_t argCount = call.args ? call.args->args.size() : 0;

    if (isSyncType(targetType)) {
        analyzeSyncMethod(call, targetType);
        return;
    }
    if (isSimdType(targetType)) {
        analyzeSimdMethod(call, targetType);
        return;
    }

    if (isCFuncType(targetType)) {
        analyzeArgs(call, call.args.get(), nullptr);
        reportError(call, describeType(targetType) + " 没有方法 ." + name + "()");
        return;
    }
    std::string typeName;
    if (const auto* methods = targetType.pointerLevel == 0 ? builtinMethods(targetType.kind, typeName) : nullptr) {
        if (isRawPtrType(targetType) || (isSpanType(targetType) && name == "raw_ptr")) {
            if (unsafeDepth == 0) {
                reportError(call, "裸指针操作 ." + name + "() 只能在 unsafe 块中使用");
            }
        }
        analyzeArgs(call, call.args.get(), nullptr);
        if (name == "span" && argCount == 1) {
            reportError(call, ".span() 接受 0 个参数（全部元素）或 2 个参数（起点和个数），实际为 1 个");
        }
        if (isSpanType(targetType)) checkSpanBulk(call, targetType, name, argCount);
        if (isRawPtrType(targetType) && name == "as_span" && argCount == 2) {
            // 第二个参数是持有这块内存的对象：span 保留它的一个引用，可以返回、比创建它的作用域活得久
            const TypeInfo owner = evaluateExprType(call.args->args[1].get());
            if (!isObjectRefType(owner) || isFuncValueType(owner) || isInterfaceType(owner)) {
                reportError(*call.args->args[1], "as_span 的第二个参数是持有这块内存的对象（例如 sys.Mapping），实际为 "
                                                 + describeType(owner));
            }
        }
        const bool storesElement = name == "push" || name == "push_front" || name == "push_back"
            || name == "send" || name == "set" || name == "insert"
            || (name == "resize" && argCount == 2);
        if (storesElement && argCount > 0 && isContainerType(targetType)) {
            expectType(call, containerElemType(targetType), call.args->args.back().get());
        }
        auto it = methods->find(name);
        if (it == methods->end()) {
            std::vector<std::string> mnames;
            for (const auto& kv : *methods) mnames.push_back(kv.first);
            std::string sug = bestSuggestion(name, mnames);
            if (!sug.empty()) {
                reportErrorWithFixIt(*call.method, "语义分析",
                                     typeName + " 不存在方法：" + name + "（您是否想写 '" + sug + "'？）", sug);
            } else {
                reportError(*call.method, typeName + " 不存在方法：" + name);
            }
        } else if (argCount < it->second.first || argCount > it->second.second) {
            std::string expectStr = it->second.first == it->second.second
                ? std::to_string(it->second.first)
                : std::to_string(it->second.first) + " 到 " + std::to_string(it->second.second);
            reportError(call, typeName + "." + name + " 参数数量不匹配：期望 " + expectStr + " 个，实际为 " + std::to_string(argCount) + " 个");
        }
        return;
    }

    if (isInterfaceType(targetType)) {
        // 接口值：按对象的实际类型分发
        const auto& methods = interfaceMethods[targetType.className];
        auto m = std::find_if(methods.begin(), methods.end(), [&](const auto& x) { return x.name == name; });
        analyzeArgs(call, call.args.get(), m != methods.end() ? &m->params : nullptr);
        if (m == methods.end()) {
            std::vector<std::string> mnames;
            for (const auto& x : methods) mnames.push_back(x.name);
            const std::string sug = bestSuggestion(name, mnames);
            if (!sug.empty()) {
                reportErrorWithFixIt(*call.method, "语义分析", "接口 " + targetType.className + " 没有方法：" + name
                                                              + "（您是否想写 '" + sug + "'？）", sug);
            } else {
                reportError(*call.method, "接口 " + targetType.className + " 没有方法：" + name);
            }
        } else if (argCount != m->params.size()) {
            reportError(call, "方法参数数量不匹配：" + name + " 需要 " + std::to_string(m->params.size()) + " 个参数，实际为 "
                              + std::to_string(argCount) + " 个");
        }
        return;
    }
    auto known = classSymbols.find(targetType.className);
    SymbolInfo* cls = known == classSymbols.end() ? nullptr : known->second;
    if (cls && targetType.pointerLevel <= 1 && !cls->methodParamTypes.count(name)) {
        // 调用存放在字段中的函数值: this.handler(x)
        for (const auto& [fieldName, type] : cls->classFields) {
            if (fieldName != name || (!isFuncValueType(type) && !isCFuncType(type))) continue;
            auto field = std::make_unique<MemberAccessExpr>(std::move(call.target), std::move(call.method));
            field->lineno = call.lineno;
            field->column = call.column;
            field->scope = currentScope;
            call.fieldCallee = std::move(field);
            analyzeValueCall(call, type, call.args.get());
            return;
        }
    }
    auto method = cls ? cls->methodParamTypes.find(name) : decltype(cls->methodParamTypes.find(name)){};
    const bool isObject = targetType.kind == SymbolKind::Class && targetType.pointerLevel <= 1;
    const bool found = isObject && cls && cls->kind == SymbolKind::Class && method != cls->methodParamTypes.end();
    if (found) {
        auto list = cls->methodParamLists.find(name);
        if (!normalizeCall(call, call.args, list == cls->methodParamLists.end() ? nullptr : list->second, name)) return;
        argCount = call.args ? call.args->args.size() : 0;
    }
    analyzeArgs(call, call.args.get(), found ? &method->second : nullptr);
    if (!isObject || targetType.className.empty() || isTupleType(targetType) || isFuncValueType(targetType)) {
        if (targetType.kind != SymbolKind::Invalid || !hasError) reportError(call, "方法调用目标不是类类型");
    } else if (!cls || cls->kind != SymbolKind::Class) {
        reportError(call, "未知的类：" + targetType.className);
    } else if (!found) {
        std::vector<std::string> mnames;
        for (const auto& kv : cls->methodParamTypes) mnames.push_back(kv.first);
        std::string sug = bestSuggestion(name, mnames);
        if (!sug.empty()) {
            reportErrorWithFixIt(*call.method, "语义分析",
                                 "方法不存在：" + name + "（您是否想写 '" + sug + "'？）", sug);
        } else {
            reportError(*call.method, "方法不存在：" + name);
        }
    } else if (argCount != method->second.size()) {
        reportError(call, "方法参数数量不匹配");
    }
}

void SemanticAnalyzer::analyzeExpr(Expr& expr)
{
    expr.scope = currentScope;
    if (auto ident = dynamic_cast<IdentExpr*>(&expr)) {
        analyzeIdent(*ident);
    } else if (auto condition = dynamic_cast<BoolExpr*>(&expr)) {
        analyzeBoolExpr(*condition);
    } else if (auto tuple = dynamic_cast<TupleExpr*>(&expr)) {
        std::vector<TypeInfo> types;
        for (const auto& element : tuple->elements) {
            analyzeExpr(*element);
            TypeInfo elemType = evaluateExprType(element.get());
            elemType.isConst = false;
            elemType.isReadonly = false;
            types.push_back(elemType);
            if (types.back().isVoid || isTupleType(types.back())) {
                reportError(*element, "此处需要单个值，实际为 " + describeType(types.back()));
            }
        }
        tuple->type = makeTupleType(std::move(types));
    } else if (auto format = dynamic_cast<FormatExpr*>(&expr)) {
        if (evalComptimeFlag("no_alloc")) {
            reportError(*format, "--no-alloc 模式下禁止使用格式化字符串（会触发堆分配）");
        }
        for (auto& part : format->parts) {
            if (!part.value) continue;
            if (!parseFormatSpec(part.specText, part.spec)) {
                reportError(*part.value, "无法识别的格式：" + part.specText + "（形如 {x:08x}、{x:>10}、{x:.2f}）");
            }
            analyzePrintable(part.value, part.spec);
        }
    } else if (auto printExpr = dynamic_cast<PrintExpr*>(&expr)) {
        for (auto& value : printExpr->values) analyzePrintable(value, {});
    } else if (auto list = dynamic_cast<ListExpr*>(&expr)) {
        analyzeList(*list);
    } else if (auto sx = dynamic_cast<SimdExpr*>(&expr)) {
        analyzeSimdExpr(*sx);
    } else if (auto cinit = dynamic_cast<ContainerInitExpr*>(&expr)) {
        resolveType(*cinit, cinit->type);
        if (evalComptimeFlag("freestanding") && cinit->type.kind == SymbolKind::Channel) {
            reportError(*cinit, "--freestanding 模式下不可使用 channel");
        }
        if (evalComptimeFlag("no_alloc")) {
            reportError(*cinit, "--no-alloc 模式下禁止分配堆容器：" + describeType(cinit->type));
        }
        const size_t argCount = cinit->args ? cinit->args->args.size() : 0;
        if (cinit->type.kind == SymbolKind::Vector || cinit->type.kind == SymbolKind::Deque) {
            if (argCount == 1 && cinit->type.kind == SymbolKind::Vector) {
                analyzeExpr(*cinit->args->args[0]);
                TypeInfo argTy = evaluateExprType(cinit->args->args[0].get());
                if (isSpanType(argTy)) {
                    // vector<T>(s) 从 span<T> 或 span<readonly T> 复制构造
                } else {
                    expectType(*cinit, i64Type, cinit->args->args[0].get());
                }
            } else if (argCount > 2) {
                analyzeArgs(*cinit, cinit->args.get(), nullptr);
                reportError(*cinit, describeType(cinit->type) + " 构造函数最多接受 2 个参数 (count, fill_value)");
            } else {
                std::vector<TypeInfo> expected;
                if (argCount >= 1) expected.push_back(i64Type);
                if (argCount == 2) expected.push_back(containerElemType(cinit->type));
                analyzeArgs(*cinit, cinit->args.get(), &expected);
            }
        } else if (cinit->type.kind == SymbolKind::Channel) {
            if (argCount > 1) {
                analyzeArgs(*cinit, cinit->args.get(), nullptr);
                reportError(*cinit, "channel 构造函数最多接受 1 个容量参数");
            } else {
                std::vector<TypeInfo> expected;
                if (argCount == 1) expected.push_back(i64Type);
                analyzeArgs(*cinit, cinit->args.get(), &expected);
            }
        } else {
            analyzeArgs(*cinit, cinit->args.get(), nullptr);
            if (argCount > 0) {
                reportError(*cinit, describeType(cinit->type) + " 构造函数不接受参数");
            }
        }
    } else if (auto tryExpr = dynamic_cast<TryExpr*>(&expr)) {
        analyzeTry(*tryExpr);
    } else if (auto* awaitExpr = dynamic_cast<AwaitExpr*>(&expr)) {
        analyzeAwait(*awaitExpr);
    } else if (dynamic_cast<CoroFrameExpr*>(&expr)) {
        // 帧地址：只由 await 生成
    } else if (auto* jobExpr = dynamic_cast<JobExpr*>(&expr)) {
        analyzeJob(*jobExpr);
    } else if (auto lambda = dynamic_cast<LambdaExpr*>(&expr)) {
        analyzeLambda(*lambda);
    } else if (auto valueCall = dynamic_cast<ValueCallExpr*>(&expr)) {
        analyzeExpr(*valueCall->callee);
        analyzeValueCall(*valueCall, evaluateExprType(valueCall->callee.get()), valueCall->args.get());
    } else if (auto superCall = dynamic_cast<SuperCallExpr*>(&expr)) {
        analyzeSuper(*superCall);
    } else if (auto binary = dynamic_cast<BinaryExpr*>(&expr)) {
        analyzeExpr(*binary->lhs);
        analyzeExpr(*binary->rhs);
        const std::string symbol(1, binary->op);
        const TypeInfo lhsType = evaluateExprType(binary->lhs.get());
        const TypeInfo rhsType = evaluateExprType(binary->rhs.get());
        if (rejectTupleOperand(*binary->lhs, lhsType) || rejectTupleOperand(*binary->rhs, rhsType)) return;
        if (isSimdType(lhsType) || isSimdType(rhsType)) {
            const std::string op = binary->op == 'l' ? "<<" : binary->op == 'r' ? ">>" : symbol;
            if (const std::string why = simdOperandProblem(op, lhsType, rhsType); !why.empty()) reportError(*binary, why);
            return;
        }
        if (std::string("+-*/%").find(binary->op) != std::string::npos) {
            if (hasOperators(lhsType, symbol)) {
                const std::string method = findOperator(*binary, lhsType, symbol, { binary->rhs.get() }, true);
                if (!method.empty()) binary->overload = makeOperatorCall(*binary, binary->lhs.get(), method, { binary->rhs.get() });
                return;
            }
            if (hasOperators(rhsType, symbol)) {
                reportError(*binary, "operator " + symbol + " 定义在 " + describeType(rhsType) + " 上，只能用于它在左侧的运算，"
                                     + "请交换两侧（例如 v * k 而不是 k * v）");
                return;
            }
            if (isUserValueOrObject(lhsType)) {
                reportError(*binary, describeType(lhsType) + " 没有定义 operator " + symbol);
                return;
            }
        }
        auto isFloaty = [](const TypeInfo& t) { return t.isFloat || t.kind == SymbolKind::Float; };
        if ((binary->op == '/' || binary->op == '%') && !isFloaty(lhsType) && !isFloaty(rhsType)) {
            ConstEvalValue divisor;
            if (tryEvalConstExpr(binary->rhs.get(), divisor) && divisor.kind == ConstEvalValue::Kind::Int && divisor.intVal == 0) {
                reportError(*binary->rhs, "整数除以零");
            }
        }
        if ((binary->op == 'l' || binary->op == 'r') && !isFloaty(lhsType) && !isFloaty(rhsType)) {
            checkConstShift(*binary->rhs, lhsType, binary->rhs.get());
        }
        if (evalComptimeFlag("no_alloc") && binary->op == '+') {
            if (isStringType(evaluateExprType(binary->lhs.get())) || isStringType(evaluateExprType(binary->rhs.get()))) {
                reportError(*binary, "--no-alloc 模式下禁止字符串拼接（会触发堆分配）");
            }
        }
    } else if (auto unary = dynamic_cast<UnaryExpr*>(&expr)) {
        analyzeExpr(*unary->rhs);
        if (rejectTupleOperand(*unary->rhs, evaluateExprType(unary->rhs.get()))) return;
        if (const TypeInfo t = evaluateExprType(unary->rhs.get()); isSimdType(t)) {
            const TypeInfo e = simdElemType(t);
            const bool flt = e.kind == SymbolKind::Float || e.isFloat;
            if (unary->op == '~' && flt) reportError(*unary, "浮点 " + describeType(t) + " 不支持运算符 ~");
            if (unary->op == '-' && e.intBits == 1 && !flt) reportError(*unary, "simd<bool, N> 不支持取负，取反用 ~");
            return;
        }
        if (unary->op == '-' && hasOperators(evaluateExprType(unary->rhs.get()), "-")) {
            const TypeInfo type = evaluateExprType(unary->rhs.get());
            const std::string method = findOperator(*unary, type, "-", {}, true);
            if (!method.empty()) unary->overload = makeOperatorCall(*unary, unary->rhs.get(), method, {});
        }
    } else if (auto funcCallExpr = dynamic_cast<FuncCallExpr*>(&expr)) {
        analyzeCall(*funcCallExpr);
    } else if (auto subscript = dynamic_cast<ArraySubscriptExpr*>(&expr)) {
        analyzeExpr(*subscript->array);
        parallelRead(subscript->array.get());
        for (const auto& index : subscript->subscript) analyzeExpr(*index);
        if (const TypeInfo base = evaluateExprType(subscript->array.get()); isSimdType(base)) {
            if (subscript->subscript.size() != 1) reportError(*subscript, "simd 的通道只有一个下标");
            else expectType(*subscript, i64Type, subscript->subscript[0].get());
            return;
        }
        if (const TypeInfo base = evaluateExprType(subscript->array.get()); hasOperators(base, "[]") || hasOperators(base, "[]=")) {
            if (subscript->subscript.size() != 1) {
                reportError(*subscript, "operator [] 只接受一个下标");
            } else if (!hasOperators(base, "[]")) {
                reportError(*subscript, describeType(base) + " 只定义了 operator []=（赋值），读取需要 operator []");
            } else {
                const std::string method = findOperator(*subscript, base, "[]", { subscript->subscript[0].get() }, true);
                if (!method.empty()) {
                    subscript->overload = makeOperatorCall(*subscript, subscript->array.get(), method, { subscript->subscript[0].get() });
                }
            }
            return;
        }
        auto* ident = dynamic_cast<IdentExpr*>(subscript->array.get());
        if (ident && !ident->symbol) return;
        const TypeInfo type = evaluateExprType(subscript->array.get());
        const std::string name = ident ? "：" + ident->ident : "";
        const bool isContainer = type.pointerLevel == 0
            && (type.kind == SymbolKind::Vector || type.kind == SymbolKind::Map || type.kind == SymbolKind::Deque || isStringType(type) || isSpanType(type));
        const bool isPointer = type.kind == SymbolKind::Pointer && type.pointerLevel > 0;
        if (type.kind == SymbolKind::Array) {
            if (type.dims.size() != subscript->subscript.size()) {
                reportError(*subscript, "下标访问与数组维度不匹配" + name);
            }
        } else if (!isContainer && !isPointer) {
            if (type.kind != SymbolKind::Invalid) {
                reportError(*subscript, "只有数组、容器与字符串可以使用下标，实际为 " + describeType(type) + name);
            }
        } else if (subscript->subscript.size() != 1) {
            reportError(*subscript, "容器或指针的下标访问只允许一个索引");
        }
    } else if (auto layoutExpr = dynamic_cast<LayoutQueryExpr*>(&expr)) {
        resolveType(*layoutExpr, layoutExpr->queryType);
        if (containsScalableSimd(layoutExpr->queryType)) {
            reportError(*layoutExpr, describeType(layoutExpr->queryType) + " 的大小运行时才知道；通道数用 simd<T>.lanes()");
            return;
        }
        struct LayoutInfo { uint64_t size = 0; uint64_t align = 1; };
        auto alignUp = [](uint64_t v, uint64_t a) -> uint64_t { return a > 1 ? ((v + a - 1) / a) * a : v; };
        std::function<LayoutInfo(const TypeInfo&)> layoutOf = [&](const TypeInfo& t) -> LayoutInfo {
            if (t.pointerLevel > 0 || t.kind == SymbolKind::String || t.kind == SymbolKind::Weak
                || t.kind == SymbolKind::RawPtr
                || isContainerType(t) || t.kind == SymbolKind::Pointer || t.kind == SymbolKind::Function) {
                return { 8, 8 };
            }
            if (t.kind == SymbolKind::Int || t.kind == SymbolKind::Enum) {
                uint64_t bytes = t.intBits <= 8 ? 1 : static_cast<uint64_t>(t.intBits / 8);
                return { bytes, bytes };
            }
            if (t.kind == SymbolKind::Float || t.isFloat) {
                uint64_t bytes = t.floatBits == 64 ? 8 : 4;
                return { bytes, bytes };
            }
            if (t.kind == SymbolKind::Array) {
                LayoutInfo elem = layoutOf(arrayElemType(t));
                uint64_t count = 1;
                for (int d : t.dims) count *= static_cast<uint64_t>(d);
                return { elem.size * count, elem.align };
            }
            if (t.kind == SymbolKind::Class) {
                auto it = classFieldLayouts.find(t.className);
                if (it == classFieldLayouts.end()) return { 8, 8 };
                const bool isUnion = unionTypeNames.count(t.className) > 0;
                const bool isPacked = structPackedMap.count(t.className) > 0 && structPackedMap[t.className];
                const uint64_t customAl = structAlignMap.count(t.className) ? structAlignMap[t.className] : 0;
                if (isUnion) {
                    uint64_t maxSize = 1, maxAlign = 1;
                    for (const auto& [fn, ft] : it->second) {
                        (void)fn;
                        LayoutInfo fl = layoutOf(ft);
                        if (fl.size > maxSize) maxSize = fl.size;
                        if (fl.align > maxAlign) maxAlign = fl.align;
                    }
                    if (customAl > maxAlign) maxAlign = customAl;
                    return { alignUp(maxSize, maxAlign), maxAlign };
                }
                uint64_t off = 0, maxAlign = 1;
                for (const auto& [fn, ft] : it->second) {
                    (void)fn;
                    LayoutInfo fl = layoutOf(ft);
                    uint64_t fieldAl = isPacked ? 1 : fl.align;
                    off = alignUp(off, fieldAl);
                    off += fl.size;
                    if (fieldAl > maxAlign) maxAlign = fieldAl;
                }
                if (customAl > maxAlign) maxAlign = customAl;
                return { alignUp(off, maxAlign), maxAlign };
            }
            return { 0, 1 };
        };
        if (layoutExpr->kind == LayoutQueryExpr::Kind::SizeOf) {
            layoutExpr->resolvedValue = layoutOf(layoutExpr->queryType).size;
        } else if (layoutExpr->kind == LayoutQueryExpr::Kind::AlignOf) {
            layoutExpr->resolvedValue = layoutOf(layoutExpr->queryType).align;
        } else {
            // offsetof(T, field)
            const std::string& cname = layoutExpr->queryType.className;
            auto it = classFieldLayouts.find(cname);
            if (it == classFieldLayouts.end()) {
                reportError(*layoutExpr, "offsetof 仅支持含字段的类或结构体类型：" + describeType(layoutExpr->queryType));
            } else {
                const bool isUnion = unionTypeNames.count(cname) > 0;
                const bool isPacked = structPackedMap.count(cname) > 0 && structPackedMap[cname];
                uint64_t off = 0;
                bool found = false;
                for (const auto& [fn, ft] : it->second) {
                    LayoutInfo fl = layoutOf(ft);
                    if (!isUnion) off = alignUp(off, isPacked ? 1 : fl.align);
                    if (fn == layoutExpr->fieldName) {
                        layoutExpr->resolvedValue = isUnion ? 0 : off;
                        found = true;
                        break;
                    }
                    if (!isUnion) off += fl.size;
                }
                if (!found) {
                    reportError(*layoutExpr, "类型 " + cname + " 中不存在字段：" + layoutExpr->fieldName);
                }
            }
        }
    } else if (auto named = dynamic_cast<StructInitExpr*>(&expr); named && (named->asCall || isNamedCall(*named))) {
        // f(x: 1) / obj.m(x: 1)：名字是函数或方法，按全部实参具名的调用分析
        if (!named->asCall) {
            auto place = [&](ASTNode& n) {
                n.fileId = named->fileId;
                n.lineno = named->lineno;
                n.column = named->column;
                n.endLine = named->endLine;
                n.endColumn = named->endColumn;
            };
            std::vector<std::unique_ptr<Expr>> values;
            std::vector<std::string> names;
            for (auto& [fieldName, value] : named->fields) {
                names.push_back(fieldName);
                values.push_back(std::move(value));
            }
            named->fields.clear();
            auto args = std::make_unique<ArgList>(std::move(values));
            args->names = std::move(names);
            place(*args);
            auto callee = std::make_unique<IdentExpr>(named->name);
            place(*callee);
            if (named->target) {
                named->asCall = std::make_unique<MethodCallExpr>(std::move(named->target), std::move(callee), std::move(args));
            } else {
                named->asCall = std::make_unique<FuncCallExpr>(std::move(callee), std::move(args));
            }
            place(*named->asCall);
        }
        analyzeExpr(*named->asCall);
        named->resolvedType = evaluateExprType(named->asCall.get());
    } else if (auto sinit = dynamic_cast<StructInitExpr*>(&expr)) {
        // 先检查是否为带负载枚举变体构造: Shape.Circle(radius: 1.0) 或 mod.Shape.Circle(radius: 1.0)
        SymbolInfo* enumSym = nullptr;
        if (sinit->target) {
            if (auto* tid = dynamic_cast<IdentExpr*>(sinit->target.get())) {
                if (SymbolInfo* s = currentScope->lookup(tid->ident); s && s->kind == SymbolKind::Enum
                    && enumSymbols.count(s->className) && enumSymbols[s->className] == s) {
                    enumSym = s;
                }
            } else if (auto* inner = dynamic_cast<MemberAccessExpr*>(sinit->target.get())) {
                if (SymbolInfo* s = moduleMember(inner->target.get(), inner->member->ident); s && s->kind == SymbolKind::Enum) {
                    enumSym = s;
                }
            }
        }
        if (enumSym && taggedEnumLayouts.count(enumSym->className)) {
            sinit->resolvedType = TypeInfo{ SymbolKind::Enum, {}, 0, false, enumSym->className };
            const auto& info = taggedEnumLayouts[enumSym->className];
            auto vit = std::find_if(info.variants.begin(), info.variants.end(),
                                    [&](const TaggedEnumVariantLayout& v) { return v.name == sinit->name; });
            if (vit == info.variants.end()) {
                for (auto& [fn, fe] : sinit->fields) { (void)fn; if (fe) analyzeExpr(*fe); }
                reportError(*sinit, "枚举 " + enumSym->className + " 不存在变体：" + sinit->name);
            } else {
                sinit->resolvedVariantTag = static_cast<int64_t>(vit->tag);
                std::set<std::string> seenFields;
                for (auto& [fn, fe] : sinit->fields) {
                    if (fe) analyzeExpr(*fe);
                    if (!seenFields.insert(fn).second) {
                        reportError(*sinit, "枚举变体 " + vit->name + " 构造中字段重复：" + fn);
                        continue;
                    }
                    auto fit = std::find_if(vit->fields.begin(), vit->fields.end(), [&](const auto& f) { return f.first == fn; });
                    if (fit == vit->fields.end()) {
                        reportError(*sinit, "枚举变体 " + vit->name + " 不存在字段：" + fn);
                    } else if (fe) {
                        expectType(*fe, fit->second, fe.get());
                    }
                }
                for (const auto& [reqName, reqType] : vit->fields) {
                    (void)reqType;
                    if (!seenFields.count(reqName)) {
                        reportError(*sinit, "枚举变体 " + vit->name + " 缺少必需字段：" + reqName);
                    }
                }
            }
        } else {
        SymbolInfo* sym = nullptr;
        if (!sinit->typeArgs.empty()) {
            // Pair<int, string>(...)：先实例化
            std::string name = sinit->name;
            if (auto* mod = dynamic_cast<IdentExpr*>(sinit->target.get())) name = mod->ident + "." + name;
            TypeInfo type{ SymbolKind::Class, {}, 1, false, name };
            type.typeParams = sinit->typeArgs;
            resolveType(*sinit, type);
            if (type.kind == SymbolKind::Class && classSymbols.count(type.className)) {
                sym = classSymbols[type.className];
                sinit->name = type.className;
            }
        } else if (sinit->target) {
            sym = moduleMember(sinit->target.get(), sinit->name);
        } else {
            sym = currentScope->lookup(sinit->name);
        }
        if (!sym || sym->kind != SymbolKind::Class || !structTypeNames.count(sym->className)) {
            for (auto& [fn, fe] : sinit->fields) { (void)fn; if (fe) analyzeExpr(*fe); }
            reportError(*sinit, "未知的 struct/union 类型：" + sinit->name);
        } else {
            sinit->resolvedType = TypeInfo{ SymbolKind::Class, {}, 0, false, sym->className };
            const auto& layout = classFieldLayouts[sym->className];
            if (unionTypeNames.count(sym->className) && sinit->fields.size() > 1) {
                reportError(*sinit, "union 构造一次只能初始化一个成员：" + sym->className);
            }
            std::set<std::string> seenFields;
            std::vector<std::string> allFieldNames;
            for (const auto& [ln, lt] : layout) { (void)lt; allFieldNames.push_back(ln); }
            for (auto& [fn, fe] : sinit->fields) {
                if (fe) analyzeExpr(*fe);
                if (!seenFields.insert(fn).second) {
                    reportError(*sinit, "结构体 " + sym->className + " 构造中字段重复：" + fn);
                    continue;
                }
                auto fit = std::find_if(layout.begin(), layout.end(), [&](const auto& f) { return f.first == fn; });
                if (fit == layout.end()) {
                    std::string sug = bestSuggestion(fn, allFieldNames);
                    if (!sug.empty()) {
                        reportErrorWithFixIt(*sinit, "语义分析",
                                             "结构体 " + sym->className + " 不存在字段：" + fn + "（您是否想写 '" + sug + "'？）", sug);
                    } else {
                        reportError(*sinit, "结构体 " + sym->className + " 不存在字段：" + fn);
                    }
                } else if (fe) {
                    expectType(*fe, fit->second, fe.get());
                }
            }
        }
        }
    } else if (auto castExpr = dynamic_cast<CastExpr*>(&expr)) {
        resolveType(*castExpr, castExpr->targetType);
        if (castExpr->value) analyzeExpr(*castExpr->value);
        if (castExpr->targetType.kind == SymbolKind::String && castExpr->targetType.pointerLevel == 0 && castExpr->value) {
            TypeInfo src = evaluateExprType(castExpr->value.get());
            if (!isSpanType(src) && !isStringType(src) && src.kind != SymbolKind::Invalid) {
                src.isInferred = src.isConst = src.isReadonly = false;
                reportError(*castExpr, "string(...) 只接受字节视图（span<byte>），实际为 " + describeType(src)
                                       + "；把值转成文字请写 f\"{x}\"");
            }
        }
        // A number from a number: an object, a container or a function value is not one (its address
        // is not a number either; rawptr<void>(...) in unsafe is the way to an address)
        if ((castExpr->targetType.kind == SymbolKind::Int || castExpr->targetType.kind == SymbolKind::Float)
            && castExpr->targetType.pointerLevel == 0 && castExpr->value) {
            TypeInfo src = evaluateExprType(castExpr->value.get());
            bool numeric = src.kind == SymbolKind::Int || src.kind == SymbolKind::Float || src.kind == SymbolKind::Enum
                           || src.kind == SymbolKind::RawPtr || src.kind == SymbolKind::TypeAlias
                           || src.kind == SymbolKind::Invalid || src.kind == SymbolKind::Pointer;
            if (!numeric) {
                src.isInferred = src.isConst = src.isReadonly = false;
                reportError(*castExpr, describeType(castExpr->targetType) + "(...) 只接受数值，实际为 " + describeType(src));
            }
        }
        if (isRawPtrType(castExpr->targetType)) {
            if (unsafeDepth == 0) {
                reportError(*castExpr, "裸指针转换 " + describeType(castExpr->targetType) + "(...) 只能在 unsafe 块中使用");
            }
            if (castExpr->value) {
                TypeInfo src = evaluateExprType(castExpr->value.get());
                // 函数值（闭包对象）可以作为不透明指针交给 C：rawptr<void>(f)，见 ABI v1 第 6 节
                bool closureToVoid = (isFuncValueType(src) || isCFuncType(src)) && rawPtrElemType(castExpr->targetType).isVoid;
                if (src.kind != SymbolKind::Int && !isRawPtrType(src) && !closureToVoid) {
                    reportError(*castExpr, "rawptr<T>(...) 只接受整数地址、另一个 rawptr，或转成 rawptr<void> 的函数值，实际为 "
                                           + describeType(src));
                }
            }
        }
    } else if (auto addrExpr = dynamic_cast<const AddressOfExpr*>(&expr)) {
        analyzeExpr(*addrExpr->target);
        if (auto* target = dynamic_cast<IdentExpr*>(addrExpr->target.get()); target && target->symbol) {
            if (target->symbol->isConst) {
                reportError(*addrExpr, "不能对编译期常量取地址：" + target->ident);
            } else if (target->symbol->isReadonly) {
                reportError(*addrExpr, "不能对只读变量取地址：" + target->ident);
            }
            target->symbol->escapes = true;
        }
    } else if (auto derefExpr = dynamic_cast<const DereferenceExpr*>(&expr)) {
        analyzeExpr(*derefExpr->pointerExpr);
    } else if (auto member = dynamic_cast<MemberAccessExpr*>(&expr)) {
        analyzeMemberAccess(*member);
    } else if (auto methodCall = dynamic_cast<MethodCallExpr*>(&expr)) {
        analyzeMethodCall(*methodCall);
    } else if (auto newExpr = dynamic_cast<NewExpr*>(&expr)) {
        analyzeNew(*newExpr);
    } else if (auto newArrExpr = dynamic_cast<const NewArrayExpr*>(&expr)) {
        if (newArrExpr->sizeExpr) analyzeExpr(*newArrExpr->sizeExpr);
        else reportError(*newArrExpr, "new 数组缺少大小表达式");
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

// 列表的元素类型取自各元素；用在类型已知的位置时再由 expectType 调整
void SemanticAnalyzer::analyzeList(ListExpr& list)
{
    list.type = TypeInfo{ SymbolKind::Vector, {} };
    TypeInfo elem{ SymbolKind::Invalid, {} };
    for (const auto& element : list.elements) {
        analyzeExpr(*element);
        const TypeInfo type = evaluateExprType(element.get());
        if (type.isVoid || isTupleType(type)) {
            reportError(*element, "此处需要单个值，实际为 " + describeType(type));
        } else if (elem.kind == SymbolKind::Invalid) {
            elem = type;
        } else if (elem.kind == SymbolKind::Int && type.kind == SymbolKind::Int && elem.pointerLevel == 0 && type.pointerLevel == 0) {
            if (elem.intBits != type.intBits) elem.intBits = std::max({ 32, elem.intBits, type.intBits });
        } else if (elem.kind == SymbolKind::Int && type.kind == SymbolKind::Float) {
            elem = type;
        } else if (elem.kind == SymbolKind::Float && type.kind == SymbolKind::Float && elem.pointerLevel == 0 && type.pointerLevel == 0) {
            elem.floatBits = std::max(elem.floatBits, type.floatBits);
        }
    }
    elem.isConst = false;
    elem.isReadonly = false;
    list.type.typeParams.push_back(elem);
    for (const auto& element : list.elements) expectType(list, elem, element.get());
}

void SemanticAnalyzer::analyzeMemberAccess(MemberAccessExpr& member)
{
    if (gToolRefs) gToolRefs->push_back(&member);
    const std::string& name = member.member->ident;
    if (gLspProbe && name == "__lsp_member") {
        gLspProbe->hit = true;
        gLspProbe->scope = currentScope;
        auto* targetIdent = dynamic_cast<IdentExpr*>(member.target.get());
        if (targetIdent && !currentScope->lookup(targetIdent->ident)) {
            gLspProbe->module = targetIdent->ident; // 模块名（或者还没声明的名字）
        } else {
            analyzeExpr(*member.target);
            gLspProbe->target = member.target.get();
        }
        return;
    }
    auto resolveEnumVariant = [&](const SymbolInfo* enumSym) -> bool {
        auto eit = enumVariantSymbols.find(enumSym->className);
        if (eit == enumVariantSymbols.end()) return false;
        auto vit = eit->second.find(name);
        if (vit != eit->second.end()) {
            member.symbol = &vit->second;
            return true;
        }
        std::vector<std::string> vnames;
        for (const auto& kv : eit->second) vnames.push_back(kv.first);
        std::string sug = bestSuggestion(name, vnames);
        if (!sug.empty()) {
            reportErrorWithFixIt(*member.member, "语义分析",
                                 "枚举 " + enumSym->className + " 不存在成员：" + name + "（您是否想写 '" + sug + "'？）", sug);
        } else {
            reportError(*member.member, "枚举 " + enumSym->className + " 不存在成员：" + name);
        }
        return true;
    };

    // 本文件枚举成员：Color.Red
    if (auto* targetIdent = dynamic_cast<IdentExpr*>(member.target.get())) {
        if (SymbolInfo* sym = currentScope->lookup(targetIdent->ident);
            sym && sym->kind == SymbolKind::Enum && enumSymbols.count(sym->className) && enumSymbols[sym->className] == sym) {
            targetIdent->symbol = sym;
            resolveEnumVariant(sym);
            return;
        }
    }
    // 导入模块的枚举成员：os.Kind.NOT_FOUND、utils.Color.GREEN
    if (auto* inner = dynamic_cast<MemberAccessExpr*>(member.target.get())) {
        if (SymbolInfo* sym = moduleMember(inner->target.get(), inner->member->ident); sym && sym->kind == SymbolKind::Enum && !sym->isConst) {
            inner->symbol = sym;
            resolveEnumVariant(sym);
            return;
        }
    }
    // 模块中的常量或函数（如 utils.trim）
    if (SymbolInfo* symbol = moduleMember(member.target.get(), name)) {
        if (symbol->kind == SymbolKind::Class) {
            reportError(member, "类名不能作为值使用：" + symbol->className);
            return;
        }
        if (symbol->kind == SymbolKind::Enum && !symbol->isConst) {
            reportError(member, "枚举类型不能作为值使用：" + symbol->className);
            return;
        }
        member.symbol = symbol;
        if (symbol->kind == SymbolKind::Function) useFunctionAsValue(member, *symbol);
        return;
    }
    if (reportUnknownMember(member, member.target.get(), name)) return;
    analyzeExpr(*member.target);
    TypeInfo targetType = evaluateExprType(member.target.get());
    if (targetType.kind == SymbolKind::Invalid && hasError) return;
    if (targetType.kind != SymbolKind::Class || targetType.className.empty() || targetType.pointerLevel > 1
        || !classSymbols.count(targetType.className)) {
        reportError(member, "成员访问目标不是类类型");
        return;
    }
    const auto& fields = classSymbols[targetType.className]->classFields;
    if (std::none_of(fields.begin(), fields.end(), [&](const auto& f) { return f.first == name; })) {
        reportError(member, "类中不存在成员：" + name);
    }
}

void SemanticAnalyzer::analyzeNew(NewExpr& expr)
{
    if (evalComptimeFlag("no_alloc")) {
        reportError(expr, "--no-alloc 模式下禁止使用 new 进行堆分配");
    }
    const size_t argCount = expr.args ? expr.args->args.size() : 0;
    SymbolInfo* cls = nullptr;
    if (!expr.typeArgs.empty()) {
        // new Stack<int>()：先实例化
        TypeInfo type{ SymbolKind::Class, {}, 1, false, expr.className->ident };
        type.typeParams = expr.typeArgs;
        resolveType(expr, type);
        if (type.kind == SymbolKind::Class && type.typeParams.empty() && classSymbols.count(type.className)) {
            cls = classSymbols[type.className];
        } else {
            analyzeArgs(expr, expr.args.get(), nullptr);
            return;
        }
    } else {
        checkPub(*expr.className, expr.className->ident);
        cls = resolveClass(expr.className->ident);
    }
    if (!cls) {
        analyzeArgs(expr, expr.args.get(), nullptr);
        SymbolInfo* templ = moduleScope->lookup(expr.className->ident);
        reportError(expr, templ && templ->genericClass
                              ? expr.className->ident + " 是泛型类型，请写出类型实参，例如 new " + expr.className->ident + "<int>()"
                              : "未知的类：" + expr.className->ident);
        return;
    }
    if (interfaceMethods.count(cls->className)) {
        analyzeArgs(expr, expr.args.get(), nullptr);
        reportError(expr, expr.className->ident + " 是接口，不能创建对象；请创建实现它的类");
        return;
    }
    if (structTypeNames.count(cls->className)) {
        analyzeArgs(expr, expr.args.get(), nullptr);
        reportError(expr, "struct/union 是值类型，请直接写作 " + expr.className->ident + "(...) 构造，无需 new");
        return;
    }
    expr.className->ident = cls->className;
    const auto* paramTypes = findCtor(cls->className, argCount);
    analyzeArgs(expr, expr.args.get(), paramTypes);
    if (argCount > 0 && !paramTypes) reportError(expr, "未找到匹配参数数量的构造函数");
}

void SemanticAnalyzer::analyzeSuper(SuperCallExpr& call)
{
    call.returnType = voidType;
    auto base = currentClass ? classBases.find(currentClass->name->ident) : classBases.end();
    if (base == classBases.end()) {
        analyzeArgs(call, call.args.get(), nullptr);
        reportError(call, "super 只能在有父类的类中使用");
        return;
    }
    analyzeExpr(*call.self);
    call.baseClass = base->second;
    const size_t argCount = call.args ? call.args->args.size() : 0;
    const std::vector<TypeInfo>* params = nullptr;
    if (call.method.empty()) {
        if (&call != leadingSuper) reportError(call, "super(...) 只能作为构造函数的第一条语句");
        params = findCtor(call.baseClass, argCount);
        if (!params && argCount > 0) reportError(call, "父类 " + call.baseClass + " 没有匹配参数数量的构造函数");
        else if (!params && !classCtorArities[call.baseClass].empty()) reportError(call, "父类 " + call.baseClass + " 没有无参构造函数");
    } else {
        SymbolInfo* cls = classSymbols[call.baseClass];
        auto method = cls->methodParamTypes.find(call.method);
        if (method == cls->methodParamTypes.end()) {
            reportError(call, "父类 " + call.baseClass + " 中不存在方法：" + call.method);
        } else {
            params = &method->second;
            call.returnType = cls->methodReturnTypes[call.method];
            if (params->size() != argCount) reportError(call, "方法参数数量不匹配");
        }
    }
    analyzeArgs(call, call.args.get(), params);
}

void SemanticAnalyzer::analyzeTry(TryExpr& expr)
{
    analyzeExpr(*expr.call);
    expr.callType = evaluateExprType(expr.call.get());
    if (!endsWithError(expr.callType)) {
        if (!hasError) reportError(expr, "try 只能用于返回 error 的调用，实际为 " + describeType(expr.callType));
        return;
    }
    std::vector<TypeInfo> rest;
    if (isTupleType(expr.callType)) rest.assign(expr.callType.typeParams.begin(), expr.callType.typeParams.end() - 1);
    const TypeInfo error = isTupleType(expr.callType) ? expr.callType.typeParams.back() : expr.callType;
    expr.type = rest.empty() ? voidType : makeTupleType(std::move(rest));

    if (returnKind != ReturnKind::Value || !endsWithError(returnType)) {
        reportError(expr, returnKind == ReturnKind::Defer ? "defer 中不能使用 try"
                                                          : "try 只能在返回 error 的函数内使用，此处请检查 err != nil");
        return;
    }
    const TypeInfo& target = isTupleType(returnType) ? returnType.typeParams.back() : returnType;
    if (!isSubclassOf(error.className, target.className)) {
        reportError(expr, "try 得到的 " + describeType(error) + " 不能作为 " + describeType(target) + " 返回");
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
        if (boolExpr.bool_lhs) checkScalarCondition(*boolExpr.bool_lhs);
        if (boolExpr.bool_rhs) checkScalarCondition(*boolExpr.bool_rhs);
    } else if (boolExpr.symbol == "!") {
        // 逻辑非：递归分析操作数
        if (boolExpr.bool_lhs) analyzeBoolExpr(*boolExpr.bool_lhs);
        if (boolExpr.bool_lhs) checkScalarCondition(*boolExpr.bool_lhs);
    } else {
        // 比较运算：分析左右表达式
        if (boolExpr.lhs) analyzeExpr(*boolExpr.lhs);
        if (boolExpr.rhs) analyzeExpr(*boolExpr.rhs);
        if (boolExpr.lhs && rejectTupleOperand(*boolExpr.lhs, evaluateExprType(boolExpr.lhs.get()))) return;
        if (boolExpr.rhs) rejectTupleOperand(*boolExpr.rhs, evaluateExprType(boolExpr.rhs.get()));
        if (boolExpr.lhs && boolExpr.rhs) {
            const TypeInfo l = evaluateExprType(boolExpr.lhs.get()), r = evaluateExprType(boolExpr.rhs.get());
            if (isSimdType(l) || isSimdType(r)) {
                if (const std::string why = simdOperandProblem(boolExpr.symbol, l, r); !why.empty()) reportError(boolExpr, why);
            }
        }
    }
}

void SemanticAnalyzer::reportError(const ASTNode& node, const std::string& msg)
{
    reportErrorAt(node, "语义分析", msg);
}
// ===== simd<T, N> =====

void SemanticAnalyzer::checkScalarCondition(const BoolExpr& condition)
{
    const TypeInfo t = evaluateExprType(&condition);
    if (isSimdType(t)) {
        reportError(condition, "条件需要一个 bool；simd 的比较得到每个通道的结果 " + describeType(t)
                               + "，请用 .any() 或 .all()");
    }
}

static bool simdFloat(const TypeInfo& e) { return e.kind == SymbolKind::Float || e.isFloat; }
static bool simdBool(const TypeInfo& e) { return !simdFloat(e) && e.kind == SymbolKind::Int && e.intBits == 1; }

// load / store 的内存：元素为 T 的 span 或 vector
static std::string simdMemoryProblem(const TypeInfo& simd, const TypeInfo& src, bool writes)
{
    TypeInfo elem = simdElemType(simd);
    TypeInfo got;
    if (isSpanType(src)) {
        got = spanElemType(src);
        if (writes && got.isReadonly) return "不能写入只读视图 " + describeType(src);
    } else if (src.kind == SymbolKind::Vector && src.pointerLevel == 0 && !src.typeParams.empty()) {
        got = src.typeParams[0];
    } else {
        return "需要 span<" + describeType(elem) + "> 或 vector<" + describeType(elem) + ">，实际为 " + describeType(src);
    }
    got.isReadonly = got.isConst = false;
    if (describeType(got) != describeType(elem)) {
        return describeType(simd) + " 需要元素为 " + describeType(elem) + " 的内存，实际为 " + describeType(src);
    }
    return "";
}

void SemanticAnalyzer::analyzeSimdExpr(SimdExpr& expr)
{
    resolveType(expr, expr.type);
    if (!simdTypeProblem(expr.type).empty()) {
        analyzeArgs(expr, expr.args.get(), nullptr);
        return;
    }
    const TypeInfo elem = simdElemType(expr.type);
    const size_t n = expr.args->args.size();
    const std::string name = describeType(expr.type);
    const bool scalable = expr.type.lanes < 0;
    if (scalable && !scalableAllowed()) {
        const std::string arch = getComptimeValue("arch");
        reportError(expr, name + " 只能用在标了可伸缩向量扩展的函数里"
                          + std::string(arch == "riscv64" ? "：@target_feature(\"v\")"
                                        : arch == "aarch64" ? "：@target_feature(\"sve\")" : "；" + arch + " 没有这种扩展"));
    }
    const auto count = [&](size_t want) {
        if (n == want) return true;
        reportError(expr, name + (expr.op.empty() ? "(...)" : "." + expr.op + "()") + " 需要 " + std::to_string(want)
                          + " 个参数，实际为 " + std::to_string(n) + " 个");
        return false;
    };
    if (expr.op.empty() && scalable) {
        analyzeArgs(expr, expr.args.get(), nullptr);
        reportError(expr, name + " 的通道数运行时才知道，不能逐个给出通道；用 " + name + ".splat(x) 或 load");
        return;
    }
    if (expr.op.empty()) {
        std::vector<TypeInfo> types(n, elem);
        analyzeArgs(expr, expr.args.get(), &types);
        if (n != static_cast<size_t>(expr.type.lanes)) {
            reportError(expr, name + "(...) 需要每个通道一个值，共 " + std::to_string(expr.type.lanes) + " 个，实际为 "
                              + std::to_string(n) + " 个；所有通道相同时用 " + name + ".splat(x)");
        }
        return;
    }
    if (expr.op == "splat") {
        std::vector<TypeInfo> types{ elem };
        if (count(1)) analyzeArgs(expr, expr.args.get(), &types);
        else analyzeArgs(expr, expr.args.get(), nullptr);
        return;
    }
    analyzeArgs(expr, expr.args.get(), nullptr);
    if (expr.op == "load") {
        if (n != 3 && !count(2)) return;
        parallelRead(expr.args->args[0].get()); // 只读：并行代码里可以直接 load 外部的 vector
        const std::string why = simdMemoryProblem(expr.type, evaluateExprType(expr.args->args[0].get()), false);
        if (!why.empty()) reportError(*expr.args->args[0], why);
        expectType(expr, i64Type, expr.args->args[1].get());
        if (n == 3) {
            const TypeInfo m = evaluateExprType(expr.args->args[2].get());
            if (!isSimdType(m) || !simdBool(simdElemType(m)) || m.lanes != expr.type.lanes) {
                reportError(*expr.args->args[2], name + ".load(s, i, m) 的 m 需要是同样通道数的掩码，实际为 " + describeType(m));
            }
        }
        return;
    }
    if (expr.op == "lanes") {
        count(0);
        return;
    }
    if (expr.op == "steps") {
        if (!std::exchange(simdStepsHere, false)) {
            reportError(expr, name + ".steps(n) 只能写在 for (i, m) in " + name + ".steps(n) { ... } 里");
            return;
        }
        if (!count(1)) return;
        expectType(expr, i64Type, expr.args->args[0].get());
        return;
    }
    if (expr.op == "active") {
        if (!count(2)) return;
        expectType(expr, i64Type, expr.args->args[0].get());
        expectType(expr, i64Type, expr.args->args[1].get());
        return;
    }
    if (expr.op == "from") {
        if (!count(1)) return;
        const TypeInfo src = evaluateExprType(expr.args->args[0].get());
        if (!isSimdType(src) || src.lanes != expr.type.lanes) {
            reportError(*expr.args->args[0], name + ".from() 需要通道数同为 " + std::to_string(expr.type.lanes)
                                             + " 的 simd，实际为 " + describeType(src));
        }
        return;
    }
    reportError(expr, name + " 没有 ." + expr.op + "()；可用 splat(x)、load(s, i)、load(s, i, m)、from(v)、lanes() 和 active(i, n)");
}

void SemanticAnalyzer::analyzeSimdMethod(MethodCallExpr& call, const TypeInfo& type)
{
    const std::string& name = call.method->ident;
    const TypeInfo elem = simdElemType(type);
    const std::string tname = describeType(type);
    const size_t n = call.args ? call.args->args.size() : 0;
    const bool flt = simdFloat(elem), mask = simdBool(elem);
    struct Shape { size_t args; int kind; }; // kind: 0 数值, 1 浮点, 2 掩码, 3 任意
    static const std::map<std::string, Shape> methods{
        { "sum", { 0, 0 } }, { "reduce_min", { 0, 0 } }, { "reduce_max", { 0, 0 } }, { "min", { 1, 0 } }, { "max", { 1, 0 } },
        { "abs", { 0, 0 } }, { "sqrt", { 0, 1 } }, { "floor", { 0, 1 } }, { "ceil", { 0, 1 } }, { "round", { 0, 1 } },
        { "fma", { 2, 1 } }, { "any", { 0, 2 } }, { "all", { 0, 2 } }, { "select", { 2, 2 } },
        { "store", { 2, 3 } }, { "with", { 2, 3 } }, { "count", { 0, 2 } },
    };
    auto it = methods.find(name);
    if (it == methods.end()) {
        analyzeArgs(call, call.args.get(), nullptr);
        std::vector<std::string> names;
        for (const auto& kv : methods) names.push_back(kv.first);
        const std::string sug = bestSuggestion(name, names);
        if (!sug.empty()) {
            reportErrorWithFixIt(*call.method, "语义分析", tname + " 没有方法：" + name + "（您是否想写 '" + sug + "'？）", sug);
        } else {
            reportError(*call.method, tname + " 没有方法：" + name);
        }
        return;
    }
    const Shape shape = it->second;
    if (name == "with") {
        std::vector<TypeInfo> types{ i64Type, elem };
        analyzeArgs(call, call.args.get(), n == 2 ? &types : nullptr);
    } else {
        analyzeArgs(call, call.args.get(), nullptr);
    }
    if (n != shape.args && !(name == "store" && n == 3)) {
        reportError(call, tname + "." + name + "() 需要 " + std::to_string(shape.args) + " 个参数，实际为 " + std::to_string(n) + " 个");
        return;
    }
    if (shape.kind == 0 && mask) { reportError(call, "掩码 " + tname + " 没有 ." + name + "()"); return; }
    if (shape.kind == 1 && !flt) { reportError(call, "." + name + "() 只用于浮点 simd，" + tname + " 不是"); return; }
    if (shape.kind == 2 && !mask) { reportError(call, "." + name + "() 只用于掩码 simd<bool, N>，" + tname + " 不是"); return; }
    const auto arg = [&](size_t i) { return call.args->args[i].get(); };
    if (name == "min" || name == "max" || name == "fma") {
        for (size_t i = 0; i < n; ++i) {
            if (const std::string why = simdOperandProblem("+", type, evaluateExprType(arg(i))); !why.empty()) reportError(*arg(i), why);
        }
    } else if (name == "store") {
        const std::string why = simdMemoryProblem(type, evaluateExprType(arg(0)), true);
        if (!why.empty()) reportError(*arg(0), why);
        expectType(call, i64Type, arg(1));
        if (n == 3) {
            const TypeInfo m = evaluateExprType(arg(2));
            if (!isSimdType(m) || !simdBool(simdElemType(m)) || m.lanes != type.lanes) {
                reportError(*arg(2), tname + ".store(s, i, m) 的 m 需要是同样通道数的掩码，实际为 " + describeType(m));
            }
        }
    } else if (name == "select") {
        const TypeInfo a = evaluateExprType(arg(0)), b = evaluateExprType(arg(1));
        const TypeInfo& v = isSimdType(a) ? a : b;
        if (!isSimdType(v)) {
            reportError(call, ".select(a, b) 至少有一个参数要是 simd，这样才能确定结果的类型");
        } else if (v.lanes != type.lanes) {
            reportError(call, tname + " 有 " + std::to_string(type.lanes) + " 个通道，" + describeType(v) + " 有 "
                              + std::to_string(v.lanes) + " 个");
        } else if (const std::string why = simdOperandProblem("+", a, b); !why.empty()) {
            reportError(call, why);
        }
    }
}

// ===== 并行函数体的检查 =====

bool SemanticAnalyzer::outsideParallel(Scope* declScope) const
{
    for (Scope* walk = declScope; walk; walk = walk->getParent()) {
        if (walk == parallelFrames.back().scope) return false;
    }
    return true;
}

// v[i] 读和 v.len()：外部容器在并行代码里允许的用法
void SemanticAnalyzer::parallelRead(const Expr* target)
{
    if (parallelFrames.empty()) return;
    auto* id = dynamic_cast<const IdentExpr*>(target);
    if (!id || !id->symbol) return;
    auto it = parallelFrames.back().uses.find(id->symbol);
    if (it != parallelFrames.back().uses.end()) it->second.second++;
}

void SemanticAnalyzer::finishParallel(const ParallelFrame& frame)
{
    for (const auto& [symbol, count] : frame.uses) {
        const TypeInfo type = typeInfoFromSymbol(symbol);
        const bool vec = type.kind == SymbolKind::Vector && type.pointerLevel == 0 && !type.typeParams.empty();
        const bool arr = type.kind == SymbolKind::Array && type.pointerLevel == 0;
        if (vec || arr) {
            const TypeInfo elem = vec ? type.typeParams[0] : arrayElemType(type);
            std::string why;
            if (!isShareable(elem, why)) {
                reportError(*frame.node, "并行执行的代码不能使用外部的 " + symbol->name + "（" + describeType(type)
                                         + "）：它的元素不能在线程间共享：" + why);
            } else if (count.second < count.first) {
                reportError(*frame.node, "外部的 " + symbol->name + " 在并行执行的代码里只能用 " + symbol->name + "[i] 读和 "
                                         + symbol->name + ".len()；要写入，请用 std.parallel_chunks 分给每一块的 span");
            }
            continue;
        }
        std::string why;
        if (!isShareable(type, why)) {
            reportError(*frame.node, "并行执行的代码不能使用外部的 " + symbol->name + "（" + describeType(type) + "）：" + why);
        }
    }
}
