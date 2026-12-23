#include <iostream>
#include <fstream>
#include <string>
#include <vector>
#include <filesystem>
#include <algorithm>
#include <map>
#include <memory>
#include <set>
#if defined(VOS_NATIVE_DRIVER) && defined(__riscv)
#include <unistd.h>
#endif

#include <llvm/IR/Function.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Bitcode/BitcodeWriter.h>

#include "ast.h"
#include "errorReporter.h"
#include "os_module.h"
#include "semanticAnalysis.h"
#include "parser.tab.hpp"

extern int yyparse();
extern void scanFile(FILE* file);      // 从头扫描一个源文件
extern void scanText(const char* text);
extern bool usesPrelude;               // 源码中用到了内建源码提供的声明
Program* rootProgram = nullptr;
bool hasError = false;

#if defined(VOS_NATIVE_DRIVER) && defined(__riscv)
static int vosSpawnAndWait(const char* path, const char* const* argv)
{
    register long a0 __asm__("a0") = reinterpret_cast<long>(path);
    register long a1 __asm__("a1") = reinterpret_cast<long>(argv);
    register long a7 __asm__("a7") = 400; // SYS_vos_spawn
    __asm__ __volatile__("ecall" : "+r"(a0) : "r"(a1), "r"(a7) : "memory");
    if (a0 <= 0) {
        return -1;
    }
    int wstatus = 0;
    register long w0 __asm__("a0") = a0;
    register long w1 __asm__("a1") = reinterpret_cast<long>(&wstatus);
    register long w2 __asm__("a2") = 0;
    register long w3 __asm__("a3") = 0;
    register long w7 __asm__("a7") = 260; // SYS_wait4
    __asm__ __volatile__("ecall" : "+r"(w0) : "r"(w1), "r"(w2), "r"(w3), "r"(w7) : "memory");
    if (w0 < 0) {
        return -1;
    }
    return (wstatus >> 8) & 0xff;
}
#endif

std::string findCommand(const std::vector<std::string>& candidates)
{
    for (const auto& name: candidates) {
        std::string check = "command -v " + name + " >/dev/null 2>&1";
        if (std::system(check.c_str()) == 0) {
            return name;
        }
    }
    return {};
}

// 解析一个源文件，失败时返回空指针（错误已报告）
static std::unique_ptr<Program> parseFile(const std::string& path)
{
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

static std::unique_ptr<Program> parseText(const std::string& name, const char* text)
{
    addBuiltinSource(name);
    rootProgram = nullptr;
    scanText(text);
    yyparse();
    std::unique_ptr<Program> program(rootProgram);
    if (program) program->moduleName = name;
    return program;
}

// 内建的 error 类型（可以继承以携带更多信息）与返回 error 的内置函数
static std::unique_ptr<Program> parsePrelude()
{
    return parseText("error",
             "class error {\n"
             "    let text: string;\n"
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
             "}\n");
}

// 加载 import 的全部文件（含间接导入）。import a.b; 依次在导入方与主程序所在目录查找 a/b.vl
static void loadModules(Program& main, const std::string& mainFile)
{
    namespace fs = std::filesystem;
    std::map<std::string, Program*> loaded{ { fs::weakly_canonical(mainFile).string(), &main } };
    std::set<std::string> names{ "error", "os" };
    std::vector<std::pair<Program*, fs::path>> queue{ { &main, fs::path(mainFile).parent_path() } };
    const fs::path mainDir = fs::path(mainFile).parent_path();
    for (size_t next = 0; next < queue.size(); ++next) {
        auto [program, directory] = queue[next];
        for (auto& import : program->imports) {
            if (import.path == "std" || import.path == "net") continue;
            if (import.path == "os") {
                Program*& module = loaded["<os>"];
                if (!module) {
                    std::unique_ptr<Program> source = parseText("os", osModuleSource);
                    module = source.get();
                    if (source) main.modules.push_back(std::move(source));
                }
                import.module = module;
                continue;
            }
            std::string relative = import.path;
            std::replace(relative.begin(), relative.end(), '.', '/');
            fs::path file;
            for (const auto& base : { directory, mainDir }) {
                if (file.empty() && fs::is_regular_file(base / (relative + ".vl"))) file = base / (relative + ".vl");
            }
            currentFileId = program->fileId;
            if (file.empty()) {
                reportErrorAt("语义分析", import.lineno, import.column,
                              "未知的模块：" + import.path + "（可用：std、net、os，或同目录下的 " + relative + ".vl）");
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
            // 不同目录下的同名模块以后缀区分
            module->moduleName = import.path;
            for (int i = 2; !names.insert(module->moduleName).second; ++i) module->moduleName = import.path + "_" + std::to_string(i);
            import.module = loaded[key] = module.get();
            queue.emplace_back(module.get(), file.parent_path());
            main.modules.push_back(std::move(module));
        }
    }
}

int main(int argc, const char* argv[]) 
{
    std::string inputFile;
    std::string outputFile = "a.out";
    std::string targetTriple;
    bool emitAST = false;
    bool emitScope = false;
    bool emitIR = false;
    bool emitBC = false;

    // 先扫描是否要显示帮助
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-help" || arg == "--help") {
            std::cout << "用法: vlangc <source.vl> [options]\n"
                      << "选项:\n"
                      << "  -emit-ast      输出 AST\n"
                      << "  -emit-scope    输出作用域信息\n"
                      << "  -emit-ir       输出 LLVM IR (.ll)\n"
                      << "  -emit-bc       输出 LLVM Bitcode (.bc)\n"
                      << "  --target <t>   指定目标平台 Triple（用于交叉编译）\n"
                      << "  -o <file>      指定输出文件名\n"
                      << "  -help          显示此帮助信息\n";
            return 0;
        }
    }

    // 参数解析
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];

        if (arg == "-emit-ast") emitAST = true;
        else if (arg == "-emit-scope") emitScope = true;
        else if (arg == "-emit-ir") emitIR = true;
        else if (arg == "-emit-bc") emitBC = true;
        else if (arg == "-o" && i + 1 < argc) {
            outputFile = argv[++i];
        }
        else if ((arg == "--target" || arg == "-target") && i + 1 < argc) {
            targetTriple = argv[++i];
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

    // 解析主程序及其导入的文件
    std::unique_ptr<Program> program = parseFile(inputFile);
    if (program && !hasError) loadModules(*program, inputFile);
    if (program && usesPrelude) {
        if (auto prelude = parsePrelude()) program->modules.insert(program->modules.begin(), std::move(prelude));
    }

    if (!program || hasError) {
        std::cerr << "语法解析失败，停止\n";
        return 1;
    }

    if (emitAST)
        program->print();

    SemanticAnalyzer analyzer;
    analyzer.analyze(*program);

    if (hasError) {
        std::cerr << "语义分析失败，停止\n";
        return 1;
    }

    llvm::LLVMContext context;
    llvm::IRBuilder<> builder(context);

    // 使用输入文件名作为 module 名
    llvm::Module module(std::filesystem::path(inputFile).filename().string(), context);
    // 修改Triple信息以适应平台
    std::string resolvedTriple = targetTriple.empty() ? llvm::sys::getDefaultTargetTriple() : targetTriple;
#if LLVM_VERSION_MAJOR >= 21
    module.setTargetTriple(llvm::Triple(resolvedTriple));
#else
    module.setTargetTriple(resolvedTriple);
#endif
    // 默认布局中 i64 仅按 4 字节对齐，与实际目标不符，会使含 i64 字段的对象尺寸偏小。
    // 支持的目标均为 64 位小端；clang / llc 会在后端替换为目标的完整布局。
    module.setDataLayout("e-i64:64-i128:128-n32:64-S128");
    CodeGenContext ctx{ context, module, builder };

    llvm::Value* val = program->codeGen(ctx);
    if (!val || hasError) {
        std::cerr << "IR生成失败，停止\n";
        return 1;
    }

    if (emitScope && program->scope)
        program->scope->print();

    if (emitIR || emitBC || outputFile.ends_with(".ll") || outputFile.ends_with(".bc")) {
        std::error_code EC;
        llvm::raw_fd_ostream out(outputFile, EC, llvm::sys::fs::OF_None);
        if (EC) {
            std::cerr << "无法写入输出文件: " << EC.message() << "\n";
            return 1;
        }

        if (emitBC || outputFile.ends_with(".bc")) {
            llvm::WriteBitcodeToFile(module, out);
        } else {
            module.print(out, nullptr);  // 输出 .ll 格式
        }
        out.flush();
    } else {
#if defined(VOS_NATIVE_DRIVER) && defined(__riscv)
        // Native vOS one-command driver: emit LLVM IR -> /bin/llc -> /bin/ld.lld
        std::string pidStr = std::to_string(static_cast<long>(getpid()));
        std::string llFile = "/tmp/__vlangc_" + pidStr + ".ll";
        std::string objFile = "/tmp/__vlangc_" + pidStr + ".o";

        {
            std::error_code EC;
            llvm::raw_fd_ostream out(llFile, EC, llvm::sys::fs::OF_None);
            if (EC) {
                std::cerr << "无法写入临时 IR 文件: " << llFile << " (" << EC.message() << ")\n";
                return 1;
            }
            module.print(out, nullptr);
            out.flush();
        }

        const char* llcArgv[] = {
            "/bin/llc",
            "-mtriple=riscv64-unknown-linux-musl",
            "-march=riscv64",
            "-mattr=+m,+a,+f,+d,+c",
            "-filetype=obj",
            llFile.c_str(),
            "-o",
            objFile.c_str(),
            nullptr
        };
        int llcRet = vosSpawnAndWait("/bin/llc", llcArgv);
        if (llcRet != 0) {
            std::cerr << "vlangc: /bin/llc failed (exit=" << llcRet << ")\n";
            std::filesystem::remove(llFile);
            return 1;
        }

        const char* lldArgv[] = {
            "/bin/ld.lld",
            "-static",
            "--gc-sections",
            "/usr/lib/crt1.o",
            "/usr/lib/crti.o",
            objFile.c_str(),
            "/usr/lib/libvlangrt.a",
            "/usr/lib/libc.a",
            "/usr/lib/libclang_rt.builtins.a",
            "/usr/lib/crtn.o",
            "-o",
            outputFile.c_str(),
            nullptr
        };
        int lldRet = vosSpawnAndWait("/bin/ld.lld", lldArgv);
        std::filesystem::remove(llFile);
        std::filesystem::remove(objFile);
        if (lldRet != 0) {
            std::cerr << "vlangc: /bin/ld.lld failed (exit=" << lldRet << ")\n";
            return 1;
        }
#else
        // 如果用户希望得到可执行文件
        std::string llFile = "tmp.ll";
        std::string bcFile = "tmp.bc";

        {
            std::error_code EC;
            llvm::raw_fd_ostream out(llFile, EC, llvm::sys::fs::OF_None);
            module.print(out, nullptr);
            out.flush();
        }

        std::string llvmAs = findCommand({"llvm-as", "llvm-as-18"});
        std::string clangBin = findCommand({"clang", "clang-18"});

        if (llvmAs.empty() || clangBin.empty()) {
            std::cerr << "未找到可用的 llvm-as 或 clang，请确认已安装 LLVM 工具链\n";
            return 1;
        }

        // 尝试找到运行时库进行链接
        std::string runtimeLib;
        // 由 LLVM 按平台获取自身路径（Linux: /proc/self/exe，macOS: _NSGetExecutablePath）
        std::filesystem::path exePath = llvm::sys::fs::getMainExecutable(
            argv[0], reinterpret_cast<void*>(&findCommand));
        std::filesystem::path exeDir = exePath.parent_path();
        // 搜索运行时库：与 vlangc 同目录，或当前目录
        for (auto& candidate : {exeDir / "libvlangrt.a", std::filesystem::path("libvlangrt.a")}) {
            if (std::filesystem::exists(candidate)) {
                runtimeLib = candidate.string();
                break;
            }
        }

        std::string cmd = llvmAs + " " + llFile + " -o " + bcFile + " && " + clangBin + " " + bcFile;
        if (!runtimeLib.empty()) {
            cmd += " " + runtimeLib;
        }
        cmd += " -o " + outputFile + " -lm -lpthread";
        int ret = system(cmd.c_str());
        if (ret != 0) {
            std::cerr << "链接失败: llvm-as 或 clang 报错\n";
            return 1;
        }

        std::filesystem::remove(llFile);
        std::filesystem::remove(bcFile);
#endif
    }

    return 0;
}