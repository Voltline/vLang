#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>
#include <unistd.h>
#if !defined(_WIN32) && !(defined(VOS_NATIVE_DRIVER) && defined(__riscv))
#include <sys/wait.h>
#endif

#include <llvm/IR/Function.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Bitcode/BitcodeWriter.h>

#include "ast.h"
#include "comptime.h"
#include "codegen_utils.h"
#include "debuginfo.h"
#include "testrunner.h"
#include "incremental.h"
#include "lsp.h"
#include <llvm/IR/Verifier.h>
#include "errorReporter.h"
#include "os_module.h"
#include "net_modules.h"
#include "protobuf_module.h"
#include "semanticAnalysis.h"
#include "parser.tab.hpp"

#define VLANGC_VERSION "0.4.0"

extern int yyparse();
extern void scanFile(FILE* file);      // 从头扫描一个源文件
extern void scanText(const char* text);
extern bool usesPrelude;               // 源码中用到了内建源码提供的声明
Program* rootProgram = nullptr;
bool hasError = false;

namespace {

void printCommand(const std::vector<std::string>& args)
{
    std::cerr << "[vlangc] exec:";
    for (const auto& a : args) {
        std::cerr << ' ' << a;
    }
    std::cerr << '\n';
}

#if defined(VOS_NATIVE_DRIVER) && defined(__riscv)
int runProcess(const std::vector<std::string>& args, bool verbose)
{
    if (args.empty()) return -1;
    if (verbose) printCommand(args);
    std::vector<const char*> cargv;
    cargv.reserve(args.size() + 1);
    for (const auto& a : args) cargv.push_back(a.c_str());
    cargv.push_back(nullptr);

    register long a0 __asm__("a0") = reinterpret_cast<long>(cargv[0]);
    register long a1 __asm__("a1") = reinterpret_cast<long>(cargv.data());
    register long a7 __asm__("a7") = 400; // SYS_vos_spawn
    __asm__ __volatile__("ecall" : "+r"(a0) : "r"(a1), "r"(a7) : "memory");
    if (a0 <= 0) return -1;

    int wstatus = 0;
    register long w0 __asm__("a0") = a0;
    register long w1 __asm__("a1") = reinterpret_cast<long>(&wstatus);
    register long w2 __asm__("a2") = 0;
    register long w3 __asm__("a3") = 0;
    register long w7 __asm__("a7") = 260; // SYS_wait4
    __asm__ __volatile__("ecall" : "+r"(w0) : "r"(w1), "r"(w2), "r"(w3), "r"(w7) : "memory");
    if (w0 < 0) return -1;
    return (wstatus >> 8) & 0xff;
}
#else
int runProcess(const std::vector<std::string>& args, bool verbose)
{
    if (args.empty()) return -1;
    if (verbose) printCommand(args);
    std::vector<char*> cargv;
    cargv.reserve(args.size() + 1);
    for (const auto& a : args) cargv.push_back(const_cast<char*>(a.c_str()));
    cargv.push_back(nullptr);

    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execvp(cargv[0], cargv.data());
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}
#endif

std::string findTool(const std::vector<std::string>& candidates)
{
    for (const auto& name : candidates) {
        if (auto found = llvm::sys::findProgramByName(name)) {
            return *found;
        }
    }
    return {};
}

std::filesystem::path makeTempPath(const std::string& tag, const std::string& ext)
{
    static int counter = 0;
    std::error_code ec;
    auto dir = std::filesystem::temp_directory_path(ec);
    if (ec || dir.empty()) dir = "/tmp";
    std::string filename = "vlangc_" + std::to_string(static_cast<long>(getpid()))
                         + "_" + std::to_string(++counter) + "_" + tag + ext;
    return dir / filename;
}

void printHelp()
{
    std::cout << "用法: vlangc [run | test | lsp | bindgen] <source.vl | header.h> [options] [-- run-args...]\n"
              << "\n编译模式:\n"
              << "  --check, -fsyntax-only  检查程序（含类型检查），不调用后端、不生成文件\n"
              << "  --run, run              编译到临时文件并立即运行，结束后自动清理\n"
              << "  test [目录或文件...]    运行 *_test.vl 中的测试（-run 名字片段、-v、-timeout 秒）\n"
              << "  lsp [-I dir...]         以 stdio 运行语言服务器（LSP）\n"
              << "  bindgen <header.h>      从 C 头文件生成 vLang FFI 绑定（支持 -o <out.vl>）\n"
              << "  -c                      仅编译为目标文件 (.o)\n"
              << "  -S                      输出目标汇编 (.s)\n"
              << "  -emit-ir                输出 LLVM IR (.ll)\n"
              << "  -emit-bc                输出 LLVM Bitcode (.bc)\n"
              << "  -emit-ast               输出 AST\n"
              << "  -emit-scope             输出作用域信息\n"
              << "\n优化与代码生成:\n"
              << "  -O0 / -O1 / -O2 / -O3 / -Os  设置优化级别\n"
              << "  -g                      生成调试信息\n"
              << "  --cache-dir <dir>       增量编译的目标文件缓存目录（默认 $VLANG_CACHE 或 ~/.cache/vlang）\n"
              << "  --no-cache              不用缓存，整个程序一起编译（VLANG_CACHE=off 同样）\n"
              << "  -emit-interface         输出各模块的接口元数据（JSON，vlm 第 1 版）\n"
              << "  --target <triple>       指定目标平台 Triple（交叉编译）\n"
              << "  --freestanding          独立/无宿主模式（仅链接 libvlangrt-core，无 libc/线程）\n"
              << "  --lifetime-placement    实验性地分开分配直接返回或存入容器的对象\n"
              << "  --no-alloc              编译期禁止一切隐式堆分配\n"
              << "  -o <file>               指定输出文件名\n"
              << "\n模块路径与链接:\n"
              << "  -I <dir>                添加 import 模块搜索目录\n"
              << "  -D <name>[=<val>]       定义条件编译标志（用于 @if）\n"
              << "  -L <dir>                添加链接库搜索目录\n"
              << "  -l <lib>                链接额外库（如 -lm、-lz）\n"
              << "  -Wl,<arg>               透传参数给链接器\n"
              << "  -static / -shared       静态链接 / 生成共享库\n"
              << "  <extra.o | extra.a>     额外参与链接的目标文件或静态库\n"
              << "\n诊断与信息:\n"
              << "  -Werror                 将所有警告视为错误\n"
              << "  -w                      抑制所有警告\n"
              << "  -ferror-limit=<N>       最多报告的错误数（默认 20，0 表示不限制）\n"
              << "  --color=auto|always|never  控制彩色诊断输出\n"
              << "  -v, --verbose           输出执行的后端命令与阶段耗时\n"
              << "  -V, --version           显示版本与默认目标信息\n"
              << "  -h, --help              显示此帮助信息\n";
}

void printVersion()
{
    std::cout << "vlangc " VLANGC_VERSION " (LLVM " LLVM_VERSION_STRING ")\n"
              << "Target: " << llvm::sys::getDefaultTargetTriple() << "\n";
}

} // namespace
std::map<std::string, std::string> gSourceOverlay;
namespace {

// 解析一个源文件，失败时返回空指针（错误已报告）
std::unique_ptr<Program> parseFile(const std::string& path)
{
    // 编辑器里尚未保存的内容优先
    if (auto it = gSourceOverlay.find(std::filesystem::weakly_canonical(path).string()); it != gSourceOverlay.end()) {
        rootProgram = nullptr;
        addBuiltinSource(path, it->second.c_str());
        scanText(it->second.c_str());
        yyparse();
        std::unique_ptr<Program> program(rootProgram);
        rootProgram = nullptr;
        if (!program) hasError = true;
        return program;
    }
    FILE* input = fopen(path.c_str(), "r");
    if (!input) {
        std::cerr << "无法打开输入文件: " << path << "\n";
        hasError = true;
        return nullptr;
    }
    rootProgram = nullptr;
    if (loadSourceFile(path)) {
        scanFile(input);
        yyparse();
    } else {
        hasError = true;
    }
    fclose(input);
    std::unique_ptr<Program> program(rootProgram);
    if (!program) hasError = true;
    return program;
}

std::unique_ptr<Program> parseText(const std::string& name, const char* text)
{
    addBuiltinSource(name, text);
    rootProgram = nullptr;
    scanText(text);
    yyparse();
    std::unique_ptr<Program> program(rootProgram);
    if (program) program->moduleName = name;
    return program;
}

// 内建的 error 类型（可以继承以携带更多信息）与返回 error 的内置函数
std::unique_ptr<Program> parsePrelude()
{
    return parseText("error",
             "class error {\n"
             "    let text: readonly string;\n"
             "    error(text: string) { this.text = text; }\n"
             "    func message() -> string { return this.text; }\n"
             "    func kind() -> int { return 0; }\n"
             "}\n"
             "func __error_text(e: error) -> string {\n"
             "    if (e == nil) { return \"nil\"; }\n"
             "    return e.message();\n"
             "}\n"
             "func parse_int(s: string) -> (i64, error) {\n"
             "    let value = __parse_int(s);\n"
             "    if (__last_ok()) { return value, nil; }\n"
             "    return 0, error(f\"invalid integer: {s}\");\n"
             "}\n"
             "func __readln() -> (string, bool) {\n"
             "    let line = readln();\n"
             "    return line, __last_ok();\n"
             "}\n"
             // 执行器：job 交给谁执行。qos 对应 vOS 的五档（docs/qos.md），unspecified 为提交者当前的类别
             "enum qos { unspecified = 0, background = 1, utility = 2, normal = 3, initiated = 4, interactive = 5 }\n"
             "interface Executor {\n"
             "    func submit(j: job, q: qos);\n"
             "    func workers() -> int;\n"
             "}\n"
             "class __Pool implements Executor {\n"
             "    func submit(j: job, q: qos) { __job_submit(j, int(q)); }\n"
             "    func workers() -> int { return __pool_workers(); }\n"
             "}\n"
             "class __Threads implements Executor {\n"
             "    func submit(j: job, q: qos) { __job_thread(j); }\n"
             "    func workers() -> int { return __pool_workers(); }\n"
             "}\n"
             "func __pool() -> Executor { return new __Pool(); }\n"
             "func __threads() -> Executor { return new __Threads(); }\n"
             "func __set_default_executor(ex: Executor) { __set_default(ex); }\n"
             "func __default_executor() -> Executor {\n"
             "    let ex = __default_executor_object();\n"
             "    if (ex == nil) { return new __Pool(); }\n"
             "    return ex;\n"
             "}\n"
             "func __qos_unspecified() -> qos { return qos.unspecified; }\n"
             "func __spawn_qos(j: job, q: qos) {\n"
             "    let ex = __default_executor_object();\n"
             "    if (ex == nil) { __job_submit(j, int(q)); } else { ex.submit(j, q); }\n"
             "}\n"
             // task<T>：spawn -> T { ... } 的结果；task_group<T>：一组任务，离开作用域时等它们全部做完
             "extern \"C\" func vlang_panic(message: string);\n"
             "class __Bell {\n"
             "    let count: readonly mutex<int>;\n"
             "    let rang: readonly condvar;\n"
             "    func ring() { this.count.lock(); this.count.set(this.count.get() + 1); this.rang.notify_all(); this.count.unlock(); }\n"
             "}\n"
             // async：一个协程在哪个执行器上恢复；等在 task 上的协程（帧地址）
             "class __AsyncCtx {\n"
             "    let ex: readonly Executor;\n"
             "    let q: readonly qos;\n"
             "    __AsyncCtx(ex: Executor, q: qos) { this.ex = ex; this.q = q; }\n"
             "}\n"
             "extern \"C\" func vlang_coro_resume(frame: i64);\n"
             "class __Waiter {\n"
             "    let c: readonly __AsyncCtx;\n"
             "    let frame: readonly i64;\n"
             "    __Waiter(c: __AsyncCtx, frame: i64) { this.c = c; this.frame = frame; }\n"
             "    func resume() { let f = this.frame; unsafe { this.c.ex.submit(job { vlang_coro_resume(f); }, this.c.q); } }\n"
             "}\n"
             "class task<T> {\n"
             "    let value: readonly mutex<T>;\n"
             "    let finished: readonly condvar;\n"
             "    let ready: readonly atomic<bool>;\n"
             "    let bells: readonly mutex<vector<__Bell>>;\n"
             "    let waiters: readonly mutex<vector<__Waiter>>;\n"
             "    func __finish(v: T) {\n"
             "        this.value.lock();\n"
             "        this.value.set(v);\n"
             "        this.ready.store(true);\n"
             "        this.finished.notify_all();\n"
             "        this.value.unlock();\n"
             "        this.bells.lock();\n"
             "        for b in this.bells.get() { b.ring(); }\n"
             "        this.bells.unlock();\n"
             "        this.waiters.lock();\n"
             "        let ws: vector<__Waiter>;\n"
             "        for w in this.waiters.get() { ws.push(w); }\n"
             "        this.waiters.unlock();\n"
             "        for w in ws { w.resume(); }\n"
             "    }\n"
             // await：已经做完时返回 true（不挂起）；否则登记，做完时在 c 的执行器上恢复 frame。
             // 判断和登记都在 value 的锁里，__finish 先在锁里置 ready，不会漏掉
             "    func __await(c: __AsyncCtx, frame: i64) -> bool {\n"
             "        this.value.lock();\n"
             "        if (this.ready.load()) { this.value.unlock(); return true; }\n"
             "        this.waiters.lock();\n"
             "        this.waiters.get().push(new __Waiter(c, frame));\n"
             "        this.waiters.unlock();\n"
             "        this.value.unlock();\n"
             "        return false;\n"
             "    }\n"
             "    func __listen(b: __Bell) { this.bells.lock(); this.bells.get().push(b); this.bells.unlock(); }\n"
             "    func wait() -> T {\n"
             "        this.value.lock();\n"
             "        while (!this.ready.load()) { this.finished.wait(this.value); }\n"
             "        let v = this.value.get();\n"
             "        this.value.unlock();\n"
             "        return v;\n"
             "    }\n"
             "    func done() -> bool { return this.ready.load(); }\n"
             "}\n"
             "func __task_new<T>() -> task<T> { return new task<T>(); }\n"
             // async(on: ex, qos: q) -> T { ... }：在 ex 上启动协程（它一直执行到第一次挂起）
             "func __async_task<T>(ex: Executor, q: qos, f: func(__AsyncCtx, task<T>)) -> task<T> {\n"
             "    let t = new task<T>();\n"
             "    let c = new __AsyncCtx(ex, q);\n"
             "    unsafe { ex.submit(job { f(c, t); }, q); }\n"
             "    return t;\n"
             "}\n"
             "func __spawn_task<T>(ex: Executor, q: qos, f: func() -> T) -> task<T> {\n"
             "    let t = new task<T>();\n"
             "    unsafe { ex.submit(job { t.__finish(f()); }, q); }\n"
             "    return t;\n"
             "}\n"
             "class task_group<T> {\n"
             "    let tasks: readonly mutex<vector<task<T>>>;\n"
             "    let taken: readonly mutex<vector<bool>>;\n"
             "    let bell: readonly __Bell;\n"
             "    task_group() { this.bell = new __Bell(); }\n"
             "    ~task_group() { this.all(); }\n"
             "    func add(t: task<T>) {\n"
             "        t.__listen(this.bell);\n"
             "        this.tasks.lock();\n"
             "        this.tasks.get().push(t);\n"
             "        this.tasks.unlock();\n"
             "        this.taken.lock();\n"
             "        this.taken.get().push(false);\n"
             "        this.taken.unlock();\n"
             "    }\n"
             "    func len() -> int { this.tasks.lock(); let n = this.tasks.get().len(); this.tasks.unlock(); return n; }\n"
             "    func __snapshot() -> vector<task<T>> {\n"
             "        let list: vector<task<T>>;\n"
             "        this.tasks.lock();\n"
             "        for t in this.tasks.get() { list.push(t); }\n"
             "        this.tasks.unlock();\n"
             "        return list;\n"
             "    }\n"
             "    func all() -> vector<T> {\n"
             "        let out: vector<T>;\n"
             "        for t in this.__snapshot() { out.push(t.wait()); }\n"
             "        return out;\n"
             "    }\n"
             "    func remaining() -> int {\n"
             "        this.taken.lock();\n"
             "        let n = 0;\n"
             "        for x in this.taken.get() { if (!x) { n += 1; } }\n"
             "        this.taken.unlock();\n"
             "        return n;\n"
             "    }\n"
             "    func next() -> T {\n"
             "        while (true) {\n"
             "            this.bell.count.lock();\n"
             "            let seen = this.bell.count.get();\n"
             "            this.bell.count.unlock();\n"
             "            let list = this.__snapshot();\n"
             "            this.taken.lock();\n"
             "            let flags = this.taken.get();\n"
             "            let left = 0;\n"
             "            for (let i = 0; i < list.len(); i += 1) {\n"
             "                if (flags[i]) { continue; }\n"
             "                left += 1;\n"
             "                if (list[i].done()) {\n"
             "                    flags[i] = true;\n"
             "                    this.taken.unlock();\n"
             "                    return list[i].wait();\n"
             "                }\n"
             "            }\n"
             "            this.taken.unlock();\n"
             "            if (left == 0) { vlang_panic(\"task_group.next(): no task left\"); }\n"
             "            this.bell.count.lock();\n"
             "            while (this.bell.count.get() == seen) { this.bell.rang.wait(this.bell.count); }\n"
             "            this.bell.count.unlock();\n"
             "        }\n"
             "        return this.tasks.get()[0].wait();\n"
             "    }\n"
             "}\n"
             "extern \"C\" func vlang_parallel_begin(lo: i32, hi: i32, grain: i32, body: rawptr<void>, helpers: i32) -> rawptr<void>;\n"
             "extern \"C\" func vlang_parallel_helpers(run: rawptr<void>) -> i32;\n"
             "extern \"C\" func vlang_parallel_help(run: rawptr<void>);\n"
             "extern \"C\" func vlang_parallel_finish(run: rawptr<void>);\n"
             "func __parallel_for_on(ex: Executor, lo: int, hi: int, grain: int, body: func(int, int)) {\n"
             "    unsafe {\n"
             "        let run = vlang_parallel_begin(i32(lo), i32(hi), i32(grain), rawptr<void>(body), i32(ex.workers() - 1));\n"
             "        let n = vlang_parallel_helpers(run);\n"
             "        for (let k = 0; k < n; k += 1) { ex.submit(job { vlang_parallel_help(run); }, qos.unspecified); }\n"
             "        vlang_parallel_finish(run);\n"
             "    }\n"
             "}\n"
             "func __parallel_chunks_on<T>(ex: Executor, out: span<T>, grain: int, body: func(span<T>, int)) {\n"
             "    unsafe {\n"
             "        let n = out.len();\n"
             "        let p = out.raw_ptr();\n"
             "        let run = func(a: int, b: int) { body(p.as_span(n).span(a, b - a), a); };\n"
             "        __parallel_for_on(ex, 0, n, grain, run);\n"
             "    }\n"
             "}\n"
             "func __parallel_reduce_on<T>(ex: Executor, lo: int, hi: int, grain: int, init: T, combine: func(T, T) -> T, body: func(int, int) -> T) -> T {\n"
             "    if (hi <= lo) { return init; }\n"
             "    let g = grain;\n"
             "    if (g < 1) { g = 1; }\n"
             "    let count = (hi - lo + g - 1) / g;\n"
             "    let parts = vector<T>(count, init);\n"
             "    unsafe {\n"
             "        let p = parts.span().raw_ptr();\n"
             "        let run = func(a: int, b: int) {\n"
             "            let k = a;\n"
             "            while (k < b) {\n"
             "                let s = lo + k * g;\n"
             "                let e = s + g;\n"
             "                if (e > hi) { e = hi; }\n"
             "                p.as_span(count)[k] = body(s, e);\n"
             "                k += 1;\n"
             "            }\n"
             "        };\n"
             "        __parallel_for_on(ex, 0, count, 1, run);\n"
             "    }\n"
             "    let acc = init;\n"
             "    for x in parts { acc = combine(acc, x); }\n"
             "    return acc;\n"
             "}\n"
             // std.parallel_chunks / std.parallel_reduce：在 std.parallel_for 之上，unsafe 中按块拿到 span 与各块的结果
             "extern \"C\" func vlang_parallel_for(lo: i32, hi: i32, grain: i32, body: rawptr<void>);\n"
             "extern \"C\" func vlang_counters_enabled() -> i32;\n"
             "extern \"C\" func vlang_counters_enable(on: i32);\n"
             "extern \"C\" func vlang_counters_reset();\n"
             "extern \"C\" func vlang_thread_allocs() -> i64;\n"
             "extern \"C\" func vlang_thread_frees() -> i64;\n"
             "extern \"C\" func vlang_thread_retains() -> i64;\n"
             "extern \"C\" func vlang_thread_releases() -> i64;\n"
             "func __counters_enabled() -> bool { return vlang_counters_enabled() != 0; }\n"
             "func __set_counters(on: bool) { if (on) { vlang_counters_enable(1); } else { vlang_counters_enable(0); } }\n"
             "func __reset_counters() { vlang_counters_reset(); }\n"
             "func __alloc_counters() -> (i64, i64, i64, i64) {\n"
             "    return vlang_thread_allocs(), vlang_thread_frees(), vlang_thread_retains(), vlang_thread_releases();\n"
             "}\n"
             "func __parallel_chunks<T>(out: span<T>, grain: int, body: func(span<T>, int)) {\n"
             "    unsafe {\n"
             "        let n = out.len();\n"
             "        let p = out.raw_ptr();\n"
             "        let run = func(a: int, b: int) { body(p.as_span(n).span(a, b - a), a); };\n"
             "        vlang_parallel_for(0, i32(n), i32(grain), rawptr<void>(run));\n"
             "    }\n"
             "}\n"
             "func __parallel_reduce<T>(lo: int, hi: int, grain: int, init: T, combine: func(T, T) -> T, body: func(int, int) -> T) -> T {\n"
             "    if (hi <= lo) { return init; }\n"
             "    let g = grain;\n"
             "    if (g < 1) { g = 1; }\n"
             "    let count = (hi - lo + g - 1) / g;\n"
             "    let parts = vector<T>(count, init);\n"
             "    unsafe {\n"
             "        let p = parts.span().raw_ptr();\n"
             "        let run = func(a: int, b: int) {\n"
             "            let k = a;\n"
             "            while (k < b) {\n"
             "                let s = lo + k * g;\n"
             "                let e = s + g;\n"
             "                if (e > hi) { e = hi; }\n"
             "                p.as_span(count)[k] = body(s, e);\n"
             "                k += 1;\n"
             "            }\n"
             "        };\n"
             "        vlang_parallel_for(0, i32(count), 1, rawptr<void>(run));\n"
             "    }\n"
             "    let acc = init;\n"
             "    for x in parts { acc = combine(acc, x); }\n"
             "    return acc;\n"
             "}\n");
}

// 是否导入了 tls 或 http：链接时要加上 -lssl -lcrypto
static bool usesTls = false;

// 加载 import 的全部文件（含间接导入）。import a.b; 依次在导入方、主程序所在目录及 -I 目录查找 a/b.vl、a/b.l25
void loadModules(Program& main, const std::string& mainFile, const std::vector<std::filesystem::path>& includeDirs)
{
    namespace fs = std::filesystem;
    std::map<std::string, Program*> loaded{ { fs::weakly_canonical(mainFile).string(), &main } };
    std::set<std::string> names{ "error", "os", "sys", "testing", "tls", "http", "websocket", "protobuf" };
    std::vector<std::pair<Program*, fs::path>> queue{ { &main, fs::path(mainFile).parent_path() } };
    const fs::path mainDir = fs::path(mainFile).parent_path();
    Program* osModule = nullptr;
    Program* sysModule = nullptr;
    Program* testingModule = nullptr;
    Program* tlsModule = nullptr;
    Program* httpModule = nullptr;
    Program* websocketModule = nullptr;
    Program* protobufModule = nullptr;
    for (size_t next = 0; next < queue.size(); ++next) {
        auto [program, directory] = queue[next];
        for (auto& import : program->imports) {
            if (evalComptimeFlag("freestanding") && (import.path == "os" || import.path == "net" || import.path == "sys" || import.path == "cpu" ||
                                                       import.path == "tls" || import.path == "http" ||
                                                       import.path == "websocket")) {
                currentFileId = program->fileId;
                reportErrorAt("语义分析", import.lineno, import.column,
                              "--freestanding 模式下不可导入宿主模块：" + import.path);
                continue;
            }
            if (import.path == "std" || import.path == "net" || import.path == "cpu" || import.path == "arch.neon"
                || import.path == "arch.rvv") continue;
            if (import.path == "os") {
                if (!osModule) {
                    if (auto module = parseText("os", osModuleSource)) {
                        osModule = module.get();
                        main.modules.push_back(std::move(module));
                    }
                }
                import.module = osModule;
                continue;
            }
            if (import.path == "sys") {
                if (!sysModule) {
                    if (auto module = parseText("sys", sysModuleSource)) {
                        sysModule = module.get();
                        main.modules.push_back(std::move(module));
                    }
                }
                import.module = sysModule;
                continue;
            }
            // tls and http are built-in source modules too; http imports tls, so they go through
            // the queue like files
            if (import.path == "tls" || import.path == "http" || import.path == "websocket" ||
                import.path == "protobuf") {
                Program*& slot = import.path == "tls" ? tlsModule : import.path == "http" ? httpModule
                               : import.path == "websocket" ? websocketModule : protobufModule;
                const char* source = import.path == "tls" ? tlsModuleSource
                                   : import.path == "http" ? httpModuleSource
                                   : import.path == "websocket" ? websocketModuleSource : protobufModuleSource;
                if (!slot) {
                    if (auto module = parseText(import.path, source)) {
                        slot = module.get();
                        queue.push_back({ slot, mainDir });
                        main.modules.push_back(std::move(module));
                    }
                }
                import.module = slot;
                usesTls = true;
                continue;
            }
            if (import.path == "testing") {
                if (!testingModule) {
                    if (auto module = parseText("testing", testingModuleSource)) {
                        testingModule = module.get();
                        main.modules.push_back(std::move(module));
                    }
                }
                import.module = testingModule;
                continue;
            }
            std::string relative = import.path;
            std::replace(relative.begin(), relative.end(), '.', '/');
            fs::path file;
            std::vector<fs::path> searchRoots{ directory, mainDir };
            for (const auto& inc : includeDirs) searchRoots.push_back(inc);
            for (const auto& base : searchRoots) {
                for (const char* extension : { ".vl", ".l25" }) {
                    if (file.empty() && fs::is_regular_file(base / (relative + extension))) {
                        file = base / (relative + extension);
                    }
                }
            }
            currentFileId = program->fileId;
            if (file.empty()) {
                reportErrorAt("语义分析", import.lineno, import.column,
                              "未知的模块：" + import.path + "（可用：std、net、os、sys、testing、tls、http、websocket、protobuf，或同目录 / -I 目录下的 " + relative + ".vl）");
                continue;
            }
            const std::string key = fs::weakly_canonical(file).string();
            auto known = loaded.find(key);
            if (known != loaded.end()) {
                if (known->second == &main) {
                    reportErrorAt("语义分析", import.lineno, import.column, "不能导入主程序所在的文件：" + import.path);
                } else {
                    import.module = known->second;
                }
                continue;
            }
            std::unique_ptr<Program> module = parseFile(file.string());
            if (!module) continue;
            module->moduleName = import.path;
            for (int i = 2; !names.insert(module->moduleName).second; ++i) {
                module->moduleName = import.path + "_" + std::to_string(i);
            }
            import.module = loaded[key] = module.get();
            queue.emplace_back(module.get(), file.parent_path());
            main.modules.push_back(std::move(module));
        }
    }
}

} // namespace

// 工具（LSP）用：按命令行编译时的步骤解析并分析 path（可以来自 gSourceOverlay），不生成代码
std::unique_ptr<Program> analyzeForTools(const std::string& path, SemanticAnalyzer& analyzer,
                                         const std::vector<std::filesystem::path>& extraIncludeDirs)
{
    resetComptimeEnv();
    setComptimeTargetTriple(llvm::sys::getDefaultTargetTriple());
    setComptimeFlag("debug", false);
    setComptimeFlag("freestanding", false);
    setComptimeFlag("no_alloc", false);
    std::unique_ptr<Program> program = parseFile(path);
    std::vector<std::filesystem::path> includeDirs = extraIncludeDirs;
    if (const char* vlangPath = std::getenv("VLANG_PATH")) {
        std::stringstream paths(vlangPath);
        std::string dir;
        while (std::getline(paths, dir, ':')) if (!dir.empty()) includeDirs.push_back(dir);
    }
    if (program) loadModules(*program, path, includeDirs);
    if (program && usesPrelude) {
        if (auto prelude = parsePrelude()) program->modules.insert(program->modules.begin(), std::move(prelude));
    }
    if (program) analyzer.analyze(*program);
    // 有些类型错误要到代码生成时才报告：语义分析没有错误时也生成一遍 IR（不调用后端），诊断与编译时一致
    if (program && !hasError && !(gLspProbe && gLspProbe->hit)) {
        static llvm::LLVMContext context; // 子进程用完即退出，不必回收
        static llvm::IRBuilder<> builder(context);
        static llvm::Module module("lsp", context);
#if LLVM_VERSION_MAJOR >= 21
        module.setTargetTriple(llvm::Triple(llvm::sys::getDefaultTargetTriple()));
#else
        module.setTargetTriple(llvm::sys::getDefaultTargetTriple());
#endif
        module.setDataLayout("e-i64:64-i128:128-n32:64-S128");
        static CodeGenContext ctx{ context, module, builder };
        program->codeGen(ctx);
    }
    return program;
}

// 重新解析某个文件中的一段源码（泛型实例化）；节点的行列号和文件与原文一致
std::unique_ptr<Program> parseSnippet(int fileId, const std::string& text)
{
    const int savedFile = currentFileId;
    const bool savedPrelude = usesPrelude;
    currentFileId = fileId;
    rootProgram = nullptr;
    scanText(text.c_str());
    yyparse();
    std::unique_ptr<Program> program(rootProgram);
    rootProgram = nullptr;
    currentFileId = savedFile;
    usesPrelude = savedPrelude;
    return program;
}


int main(int argc, const char* argv[])
{
    auto startTime = std::chrono::steady_clock::now();

    std::string inputFile;
    std::string outputFile;
    std::string targetTriple;
    std::string optLevel;
    bool emitAST = false;
    bool emitScope = false;
    bool emitIR = false;
    bool emitBC = false;
    bool emitObj = false;
    bool emitAsm = false;
    bool checkOnly = false;
    bool runMode = false;
    bool debugInfo = false;
    bool verbose = false;
    bool staticLink = false;
    bool sharedLink = false;
    bool freestanding = false;
    bool noAlloc = false;
    bool lifetimePlacement = false;
    bool emitInterface = false;
    std::string cacheDir;     // 空：默认目录；"off"：不用缓存
    bool testHarness = false; // vlangc test 内部使用：给测试文件加上运行测试的 main

    std::vector<std::filesystem::path> includeDirs;
    std::vector<std::string> libDirs;
    std::vector<std::string> libs;
    std::vector<std::string> wlFlags;
    std::vector<std::string> extraInputs;
    std::vector<std::string> runArgs;
    std::vector<std::pair<std::string, std::string>> comptimeDefines;

    // 扫描 --help / --version
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--") break;
        if (arg == "-h" || arg == "-help" || arg == "--help") {
            printHelp();
            return 0;
        }
        if (arg == "-V" || arg == "--version") {
            printVersion();
            return 0;
        }
    }

    // 参数解析
    int i = 1;
    if (i < argc && std::string(argv[i]) == "bindgen") {
        std::filesystem::path exePath = llvm::sys::fs::getMainExecutable(
            argv[0], reinterpret_cast<void*>(&findTool));
        std::filesystem::path exeDir = exePath.parent_path();
        std::string scriptPath;
        for (const auto& cand : { exeDir / "tools" / "vlang_bindgen.py",
                                  std::filesystem::path("tools/vlang_bindgen.py") }) {
            if (std::filesystem::exists(cand)) {
                scriptPath = cand.string();
                break;
            }
        }
        if (scriptPath.empty()) {
            std::cerr << "vlangc bindgen: 未找到 tools/vlang_bindgen.py\n";
            return 1;
        }
        std::string pyBin = findTool({"python3", "python"});
        if (pyBin.empty()) {
            std::cerr << "vlangc bindgen: 未找到 python3\n";
            return 1;
        }
        std::vector<std::string> bgArgs{ pyBin, scriptPath };
        for (int j = i + 1; j < argc; ++j) bgArgs.push_back(argv[j]);
        return runProcess(bgArgs, false);
    }
    if (i < argc && std::string(argv[i]) == "lsp") {
        return runLanguageServer(std::vector<std::string>(argv + i + 1, argv + argc), VLANGC_VERSION);
    }
    if (i < argc && std::string(argv[i]) == "test") {
        std::vector<std::string> testArgs(argv + i + 1, argv + argc);
        return runTests(llvm::sys::fs::getMainExecutable(argv[0], reinterpret_cast<void*>(&findTool)), testArgs);
    }
    if (i < argc && std::string(argv[i]) == "run") {
        runMode = true;
        ++i;
    }

    for (; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--") {
            for (++i; i < argc; ++i) runArgs.push_back(argv[i]);
            break;
        }
        if (arg == "-emit-ast") emitAST = true;
        else if (arg == "--test-harness") testHarness = true;
        else if (arg == "-emit-scope") emitScope = true;
        else if (arg == "-emit-ir") emitIR = true;
        else if (arg == "-emit-bc") emitBC = true;
        else if (arg == "-c") emitObj = true;
        else if (arg == "-S") emitAsm = true;
        else if (arg == "--check" || arg == "-fsyntax-only") checkOnly = true;
        else if (arg == "--run" || (arg == "run" && !runMode && inputFile.empty() && !std::filesystem::exists(arg))) runMode = true;
        else if (arg == "-g") debugInfo = true;
        else if (arg == "--no-cache") cacheDir = "off";
        else if (arg == "--cache-dir" && i + 1 < argc) cacheDir = argv[++i];
        else if (arg == "-emit-interface") emitInterface = true;
        else if (arg == "-v" || arg == "--verbose") verbose = true;
        else if (arg == "-static") staticLink = true;
        else if (arg == "-shared") sharedLink = true;
        else if (arg == "--freestanding") freestanding = true;
        else if (arg == "--lifetime-placement") lifetimePlacement = true;
        else if (arg == "--no-alloc") noAlloc = true;
        else if (arg == "-Werror") setWarningsAsErrors(true);
        else if (arg == "-w") setSuppressWarnings(true);
        else if (arg == "-O0" || arg == "-O1" || arg == "-O2" || arg == "-O3" || arg == "-Os" || arg == "-Oz") {
            optLevel = arg;
        }
        else if (arg == "-o" && i + 1 < argc) {
            outputFile = argv[++i];
        }
        else if ((arg == "--target" || arg == "-target") && i + 1 < argc) {
            targetTriple = argv[++i];
        }
        else if (arg.rfind("--target=", 0) == 0) {
            targetTriple = arg.substr(9);
        }
        else if (arg == "-I" && i + 1 < argc) {
            includeDirs.push_back(argv[++i]);
        }
        else if (arg.rfind("-I", 0) == 0 && arg.size() > 2) {
            includeDirs.push_back(arg.substr(2));
        }
        else if (arg == "-D" && i + 1 < argc) {
            std::string def = argv[++i];
            size_t eq = def.find('=');
            if (eq == std::string::npos) comptimeDefines.emplace_back(def, "true");
            else comptimeDefines.emplace_back(def.substr(0, eq), def.substr(eq + 1));
        }
        else if (arg.rfind("-D", 0) == 0 && arg.size() > 2) {
            std::string def = arg.substr(2);
            size_t eq = def.find('=');
            if (eq == std::string::npos) comptimeDefines.emplace_back(def, "true");
            else comptimeDefines.emplace_back(def.substr(0, eq), def.substr(eq + 1));
        }
        else if (arg == "-L" && i + 1 < argc) {
            libDirs.push_back(argv[++i]);
        }
        else if (arg.rfind("-L", 0) == 0 && arg.size() > 2) {
            libDirs.push_back(arg.substr(2));
        }
        else if (arg == "-l" && i + 1 < argc) {
            libs.push_back(argv[++i]);
        }
        else if (arg.rfind("-l", 0) == 0 && arg.size() > 2) {
            libs.push_back(arg.substr(2));
        }
        else if (arg.rfind("-Wl,", 0) == 0) {
            wlFlags.push_back(arg);
        }
        else if (arg.rfind("-ferror-limit=", 0) == 0) {
            setErrorLimit(std::atoi(arg.c_str() + 14));
        }
        else if (arg == "--color=always" || arg == "-fcolor-diagnostics") {
            setColorMode(ColorMode::Always);
        }
        else if (arg == "--color=never" || arg == "-fno-color-diagnostics") {
            setColorMode(ColorMode::Never);
        }
        else if (arg == "--color=auto") {
            setColorMode(ColorMode::Auto);
        }
        else if ((arg.ends_with(".o") || arg.ends_with(".a") || arg.ends_with(".so") || arg.ends_with(".dylib"))
                 && std::filesystem::exists(arg)) {
            extraInputs.push_back(arg);
        }
        else if (inputFile.empty() && std::filesystem::exists(arg)) {
            inputFile = arg;
        }
        else {
            std::cerr << "未知参数或无效文件: " << arg << "\n";
            return 1;
        }
    }

    if (inputFile.empty()) {
        std::cerr << "未指定源代码文件，请使用 --help 查看用法\n";
        return 1;
    }

    // 默认输出文件名
    std::filesystem::path stem = std::filesystem::path(inputFile).stem();
    std::filesystem::path tempRunExe;
    if (runMode && outputFile.empty()) {
        tempRunExe = makeTempPath("run", "");
        outputFile = tempRunExe.string();
    } else if (outputFile.empty()) {
        if (emitIR) outputFile = stem.string() + ".ll";
        else if (emitBC) outputFile = stem.string() + ".bc";
        else if (emitObj) outputFile = stem.string() + ".o";
        else if (emitAsm) outputFile = stem.string() + ".s";
        else outputFile = "a.out";
    }

    // 初始化条件编译环境（@if）
    resetComptimeEnv();
    setComptimeTargetTriple(targetTriple.empty() ? llvm::sys::getDefaultTargetTriple() : targetTriple);
    setComptimeFlag("debug", debugInfo);
    setComptimeFlag("freestanding", freestanding);
    setComptimeFlag("no_alloc", noAlloc);
    for (const auto& [k, v] : comptimeDefines) {
        setComptimeDefine(k, v);
    }

    // 解析主程序及其导入的文件
    std::unique_ptr<Program> program = parseFile(inputFile);
    if (program && testHarness) {
        std::vector<std::string> tests;
        std::string problem;
        const std::string harness = makeTestMain(*program, tests, problem);
        currentFileId = program->fileId;
        if (!problem.empty()) {
            reportErrorAt("语义分析", 1, 1, problem);
        } else {
            program->imports.push_back({ "os", "__test_os", 1, 1 });
            if (auto extra = parseSnippet(program->fileId, harness)) {
                for (auto& f : extra->functions) program->functions.push_back(std::move(f));
            }
        }
    }
    // 模块搜索路径：-I 目录，然后是 VLANG_PATH（以 : 分隔）和安装目录 <prefix>/lib/vlang
    if (const char* vlangPath = std::getenv("VLANG_PATH")) {
        std::string paths = vlangPath;
        for (size_t start = 0; start <= paths.size();) {
            size_t end = paths.find(':', start);
            if (end == std::string::npos) end = paths.size();
            if (end > start) includeDirs.push_back(paths.substr(start, end - start));
            start = end + 1;
        }
    }
    {
        std::filesystem::path exe = llvm::sys::fs::getMainExecutable(argv[0], reinterpret_cast<void*>(&findTool));
        includeDirs.push_back(exe.parent_path().parent_path() / "lib" / "vlang");
    }
    if (program && !errorLimitReached()) loadModules(*program, inputFile, includeDirs);
    if (program && usesPrelude) {
        if (auto prelude = parsePrelude()) program->modules.insert(program->modules.begin(), std::move(prelude));
    }

    if (!program) {
        printDiagnosticSummary();
        return 1;
    }

    if (emitAST && !hasError)
        program->print();

    SemanticAnalyzer analyzer;
    if (!errorLimitReached()) {
        analyzer.analyze(*program);
    }

    if (hasError) {
        printDiagnosticSummary();
        return 1;
    }

    if (emitScope && program->scope)
        program->scope->print();

    if (emitInterface) {
        const std::string text = moduleInterfaces(*program);
        if (outputFile.empty() || outputFile == "-" || outputFile == "a.out") std::cout << text;
        else std::ofstream(outputFile) << text;
        return 0;
    }

    llvm::LLVMContext context;
    llvm::IRBuilder<> builder(context);

    llvm::Module module(std::filesystem::path(inputFile).filename().string(), context);
    std::string resolvedTriple = targetTriple.empty() ? llvm::sys::getDefaultTargetTriple() : targetTriple;
#if LLVM_VERSION_MAJOR >= 21
    module.setTargetTriple(llvm::Triple(resolvedTriple));
#else
    module.setTargetTriple(resolvedTriple);
#endif
    module.setDataLayout("e-i64:64-i128:128-n32:64-S128");
    CodeGenContext ctx{ context, module, builder };
    ctx.lifetimePlacement = lifetimePlacement && !freestanding;
    if (checkOnly) {
        // 有些类型错误要到代码生成时才报告：--check 也生成一遍 IR（不调用后端）
        program->codeGen(ctx);
        printDiagnosticSummary();
        if (hasError) return 1;
        if (verbose) {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - startTime).count();
            std::cerr << "[vlangc] check ok (" << ms << " ms)\n";
        }
        return 0;
    }

    if (debugInfo) debugInit(module, inputFile, !optLevel.empty() && optLevel != "-O0");

    llvm::Value* val = program->codeGen(ctx);
    if (!val || hasError) {
        printDiagnosticSummary();
        return 1;
    }
    if (debugInfo) {
        debugFinalize(module);
        std::string problems;
        llvm::raw_string_ostream os(problems);
        if (llvm::verifyModule(module, &os)) {
            std::cerr << "内部错误：生成的调试信息无效\n" << problems.substr(0, 4000) << "\n";
            return 1;
        }
    }
    printDiagnosticSummary();
    promoteFeatureLocals(module);

    if (emitIR || emitBC || (!emitObj && !emitAsm && !runMode &&
                             (outputFile.ends_with(".ll") || outputFile.ends_with(".bc")))) {
        std::error_code EC;
        llvm::raw_fd_ostream out(outputFile, EC, llvm::sys::fs::OF_None);
        if (EC) {
            std::cerr << "无法写入输出文件: " << EC.message() << "\n";
            return 1;
        }
        if (emitBC || outputFile.ends_with(".bc")) {
            llvm::WriteBitcodeToFile(module, out);
        } else {
            module.print(out, nullptr);
        }
        out.flush();
        return 0;
    }

    // 写入并发安全的临时 LLVM IR 文件
    std::filesystem::path llFile = makeTempPath("ir", ".ll");
    {
        std::error_code EC;
        llvm::raw_fd_ostream out(llFile.string(), EC, llvm::sys::fs::OF_None);
        if (EC) {
            std::cerr << "无法写入临时 IR 文件: " << llFile.string() << " (" << EC.message() << ")\n";
            return 1;
        }
        module.print(out, nullptr);
        out.flush();
    }

    int exitCode = 0;

#if defined(VOS_NATIVE_DRIVER) && (defined(__riscv) || defined(__aarch64__))
    // async 函数是 LLVM 协程：llc 不会拆分它们，要走 clang 的流水线（其中有协程的几个 pass）
    bool coroutines = false;
    for (const auto& f : module) coroutines = coroutines || f.isPresplitCoroutine();
    // Native vOS driver: /bin/llc -> (/bin/ld.lld). Programs start with vos_spawn on RISC-V and
    // with fork and exec elsewhere (runProcess).
    std::filesystem::path objFile = emitObj ? std::filesystem::path(outputFile) : makeTempPath("obj", ".o");
    std::vector<std::string> llcArgs{ "/bin/llc", "-mtriple=" + resolvedTriple };
    if (coroutines) {
        llcArgs = { "/usr/bin/clang", "--target=" + resolvedTriple, "-Wno-override-module", emitAsm ? "-S" : "-c" };
        if (resolvedTriple.rfind("riscv64", 0) == 0) {
            llcArgs.push_back("-march=rv64imafdc");
            llcArgs.push_back("-mabi=lp64d");
        } else {
            llcArgs.push_back("-mno-outline-atomics"); // As llc: inline atomics, no __aarch64_* helpers
        }
        if (!optLevel.empty()) llcArgs.push_back(optLevel);
        llcArgs.push_back("-x");
        llcArgs.push_back("ir");
    } else {
        if (resolvedTriple.rfind("aarch64", 0) == 0) {
            llcArgs.push_back("-march=aarch64");
        } else {
            llcArgs.push_back("-march=riscv64");
            llcArgs.push_back("-mattr=+m,+a,+f,+d,+c");
        }
        if (!optLevel.empty()) {
            llcArgs.push_back(optLevel == "-Os" || optLevel == "-Oz" ? "-O2" : optLevel);
        }
        llcArgs.push_back(emitAsm ? "-filetype=asm" : "-filetype=obj");
    }
    llcArgs.push_back(llFile.string());
    llcArgs.push_back("-o");
    llcArgs.push_back(emitAsm ? outputFile : objFile.string());

    int llcRet = runProcess(llcArgs, verbose);
    std::filesystem::remove(llFile);
    if (llcRet != 0) {
        std::cerr << "vlangc: " << llcArgs[0] << " failed (exit=" << llcRet << ")\n";
        if (!emitObj && !emitAsm) std::filesystem::remove(objFile);
        return 1;
    }

    if (!emitObj && !emitAsm) {
        std::vector<std::string> lldArgs{ "/bin/ld.lld" };
        if (sharedLink) {
            lldArgs.push_back("-shared");
        } else {
            lldArgs.push_back("-static");
            lldArgs.push_back("--gc-sections");
            lldArgs.push_back("/usr/lib/crt1.o");
            lldArgs.push_back("/usr/lib/crti.o");
        }
        lldArgs.push_back(objFile.string());
        for (const auto& extra : extraInputs) lldArgs.push_back(extra);
        for (const auto& dir : libDirs) lldArgs.push_back("-L" + dir);
        for (const auto& lib : libs) lldArgs.push_back("-l" + lib);
        if (usesTls) {
            lldArgs.push_back("-lssl");
            lldArgs.push_back("-lcrypto");
        }
        for (const auto& wf : wlFlags) {
            if (wf.size() > 4) lldArgs.push_back(wf.substr(4));
        }
        lldArgs.push_back(freestanding ? "/usr/lib/libvlangrt-core.a" : "/usr/lib/libvlangrt.a");
        if (!freestanding) lldArgs.push_back("/usr/lib/libc.a");
        lldArgs.push_back("/usr/lib/libclang_rt.builtins.a");
        if (!sharedLink) lldArgs.push_back("/usr/lib/crtn.o");
        lldArgs.push_back("-o");
        lldArgs.push_back(outputFile);

        int lldRet = runProcess(lldArgs, verbose);
        std::filesystem::remove(objFile);
        if (lldRet != 0) {
            std::cerr << "vlangc: /bin/ld.lld failed (exit=" << lldRet << ")\n";
            return 1;
        }
    }
#else
    std::string clangBin = findTool({"clang", "clang-23", "clang-21", "clang-20", "clang-19", "clang-18"});
    if (clangBin.empty()) {
        std::filesystem::remove(llFile);
        std::cerr << "未找到可用的 clang，请确认已安装 LLVM 工具链\n";
        return 1;
    }

    std::vector<std::string> cmd{ clangBin };
    if (!targetTriple.empty()) {
        cmd.push_back("--target=" + targetTriple);
    }
    if (!optLevel.empty()) cmd.push_back(optLevel);
    if (debugInfo) cmd.push_back("-g");

    if (emitAsm) {
        cmd.push_back("-S");
        cmd.push_back(llFile.string());
        cmd.push_back("-o");
        cmd.push_back(outputFile);
    } else if (emitObj) {
        cmd.push_back("-c");
        cmd.push_back(llFile.string());
        cmd.push_back("-o");
        cmd.push_back(outputFile);
    } else {
        // 增量编译：按源文件拆开，没变的模块直接用缓存里的目标文件
        std::vector<std::string> objects;
        if (cacheDir.empty()) cacheDir = defaultCacheDir();
        if (!cacheDir.empty() && cacheDir != "off") {
            std::vector<SplitPart> parts;
            std::string why;
            if (splitModule(module, *program, parts, why)) {
                ObjectCache cache;
                cache.dir = cacheDir;
                cache.compileArgs = cmd; // clang、目标、优化级别、-g
                cache.salt = "vlangc " VLANGC_VERSION " " LLVM_VERSION_STRING;
                cache.verbose = verbose;
                if (!buildObjects(cache, parts, objects)) {
                    objects.clear();
                    if (verbose) std::cerr << "[vlangc] 增量编译失败，改为整体编译\n";
                } else if (verbose) {
                    std::cerr << "[vlangc] 增量编译：" << parts.size() << " 个模块，重新编译 " << cache.rebuilt << " 个\n";
                }
            } else if (verbose) {
                std::cerr << "[vlangc] 无法按模块拆分（" << why << "），改为整体编译\n";
            }
        }
        if (staticLink) cmd.push_back("-static");
        if (sharedLink) cmd.push_back("-shared");
        if (objects.empty()) cmd.push_back(llFile.string());
        else cmd.insert(cmd.end(), objects.begin(), objects.end());
        for (const auto& extra : extraInputs) cmd.push_back(extra);

        // 搜索运行时库：与 vlangc 同目录，或当前目录
        const std::string rtFileName = freestanding ? "libvlangrt-core.a" : "libvlangrt.a";
        std::string runtimeLib;
        std::filesystem::path exePath = llvm::sys::fs::getMainExecutable(
            argv[0], reinterpret_cast<void*>(&findTool));
        std::filesystem::path exeDir = exePath.parent_path();
        for (const auto& candidate : { exeDir / rtFileName, std::filesystem::path(rtFileName) }) {
            if (std::filesystem::exists(candidate)) {
                runtimeLib = candidate.string();
                break;
            }
        }
        if (verbose && !runtimeLib.empty()) {
            std::cerr << "[vlangc] runtime: " << runtimeLib << '\n';
        }
        if (!runtimeLib.empty()) cmd.push_back(runtimeLib);
        for (const auto& dir : libDirs) cmd.push_back("-L" + dir);
        for (const auto& lib : libs) cmd.push_back("-l" + lib);
        if (usesTls) {
            // OpenSSL 3: $VLANG_OPENSSL_DIR, else Homebrew's on macOS, else the system's
            std::vector<std::string> sslDirs;
            if (const char* dir = std::getenv("VLANG_OPENSSL_DIR")) sslDirs.push_back(std::string(dir) + "/lib");
            sslDirs.push_back("/opt/homebrew/opt/openssl@3/lib");
            sslDirs.push_back("/usr/local/opt/openssl@3/lib");
            for (const auto& dir : sslDirs) {
                if (std::filesystem::exists(std::filesystem::path(dir) / "libssl.a") ||
                    std::filesystem::exists(std::filesystem::path(dir) / "libssl.dylib")) {
                    cmd.push_back("-L" + dir);
                    break;
                }
            }
            cmd.push_back("-lssl");
            cmd.push_back("-lcrypto");
        }
        for (const auto& wf : wlFlags) cmd.push_back(wf);
        cmd.push_back("-o");
        cmd.push_back(outputFile);
        if (!freestanding) {
            cmd.push_back("-lm");
            cmd.push_back("-lpthread");
        }
    }

    int ret = runProcess(cmd, verbose);
    std::filesystem::remove(llFile);
    if (ret != 0) {
        std::cerr << "后端编译/链接失败 (exit=" << ret << ")\n";
        return 1;
    }
#endif

    if (verbose) {
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - startTime).count();
        std::cerr << "[vlangc] done in " << ms << " ms -> " << outputFile << "\n";
    }

    if (runMode) {
        std::vector<std::string> execArgs{ outputFile };
        for (const auto& a : runArgs) execArgs.push_back(a);
        exitCode = runProcess(execArgs, verbose);
        if (!tempRunExe.empty()) {
            std::error_code ec;
            std::filesystem::remove(tempRunExe, ec);
        }
    }

    return exitCode;
}
