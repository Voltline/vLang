// vlangc test：找出 *_test.vl，把每个文件编译成一个测试程序，再逐个在单独的进程里运行其中的测试。
// 测试是测试文件里的 func test_名字() -> error，返回 nil 表示通过。单独的进程让 panic 和死循环只影响一个测试
#include "testrunner.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ast.h"

namespace fs = std::filesystem;

namespace {

struct Outcome {
    int status = -1;    // 退出码；被信号终止时为 128 + 信号
    bool timedOut = false;
    std::string output; // 标准输出与标准错误
};

// 运行一个进程并收集输出；超过 timeoutSeconds 秒就结束它
Outcome capture(const std::vector<std::string>& args, int timeoutSeconds)
{
    Outcome result;
    int fds[2];
    if (pipe(fds) != 0) return result;
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return result;
    }
    if (pid == 0) {
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        close(fds[0]);
        close(fds[1]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) dup2(devnull, STDIN_FILENO);
        std::vector<char*> argv;
        for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execv(argv[0], argv.data());
        _exit(127);
    }
    close(fds[1]);
    fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSeconds);
    int status = 0;
    bool exited = false;
    char buf[4096];
    while (true) {
        ssize_t n;
        while ((n = read(fds[0], buf, sizeof buf)) > 0) result.output.append(buf, static_cast<size_t>(n));
        if (!exited && waitpid(pid, &status, WNOHANG) == pid) exited = true;
        if (exited && n == 0) break;      // 已退出且读完
        if (exited && n < 0) {             // 已退出：管道里可能还有子进程的子进程，不再等
            break;
        }
        if (!exited && std::chrono::steady_clock::now() > deadline) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            exited = true;
            result.timedOut = true;
            break;
        }
        usleep(2000);
    }
    close(fds[0]);
    if (WIFEXITED(status)) result.status = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) result.status = 128 + WTERMSIG(status);
    return result;
}

void collect(const fs::path& path, std::vector<fs::path>& files)
{
    std::error_code ec;
    if (fs::is_directory(path, ec)) {
        for (auto it = fs::recursive_directory_iterator(path, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (ec) break;
            const std::string name = it->path().filename().string();
            if (it->is_directory() && (name.starts_with(".") || name == "build")) {
                it.disable_recursion_pending();
                continue;
            }
            if (it->is_regular_file() && name.ends_with("_test.vl")) files.push_back(it->path());
        }
    } else if (fs::is_regular_file(path, ec)) {
        files.push_back(path);
    } else {
        std::cerr << "vlangc test: 找不到 " << path.string() << "\n";
    }
}

std::string indent(const std::string& text)
{
    std::string out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) out += "    " + line + "\n";
    return out;
}

} // namespace

// 在测试文件后面加上运行测试的 main：
//   程序 --list        列出测试
//   程序 test_名字      运行这个测试；失败时打印 error 并以 1 退出
std::string makeTestMain(const Program& program, std::vector<std::string>& tests, std::string& problem)
{
    for (const auto& func : program.functions) {
        const std::string& name = func->name->ident;
        if (name == "main") {
            problem = "测试文件不能包含 main";
            return "";
        }
        if (!name.starts_with("test_")) continue;
        const bool noParams = !func->params || func->params->params.empty();
        const TypeInfo& ret = func->returnType;
        const bool returnsError = ret.kind == SymbolKind::Class && ret.className == "error" && ret.typeParams.empty();
        if (noParams && returnsError && func->typeParams.empty()) tests.push_back(name);
    }
    std::string text = "func main() -> int {\n"
                       "    let args = __test_os.args();\n"
                       "    if (args.len() < 2) { eprintln(\"用法：程序 --list | 程序 test_名字\"); return 2; }\n"
                       "    let which = args[1];\n"
                       "    if (which == \"--list\") {\n";
    for (const auto& t : tests) text += "        println(\"" + t + "\");\n";
    text += "        return 0;\n    }\n";
    for (const auto& t : tests) {
        text += "    if (which == \"" + t + "\") {\n"
                "        let err = " + t + "();\n"
                "        if (err != nil) { println(err); return 1; }\n"
                "        return 0;\n"
                "    }\n";
    }
    text += "    eprintln(f\"没有这个测试：{which}\");\n    return 2;\n}\n";
    return text;
}

int runTests(const std::string& vlangc, const std::vector<std::string>& args)
{
    std::vector<fs::path> roots;
    std::vector<std::string> passthrough; // 交给编译的选项（-I、-D、--target 以外的都不需要）
    std::string filter;
    bool verbose = false;
    int timeout = 60;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "-run" && i + 1 < args.size()) filter = args[++i];
        else if (a == "-v") verbose = true;
        else if (a == "-timeout" && i + 1 < args.size()) timeout = std::max(1, std::atoi(args[++i].c_str()));
        else if ((a == "-I" || a == "-D") && i + 1 < args.size()) {
            passthrough.push_back(a);
            passthrough.push_back(args[++i]);
        } else if (a.starts_with("-I") || a.starts_with("-D") || a == "-g" || a.starts_with("-O")) {
            passthrough.push_back(a);
        } else if (a.starts_with("-")) {
            std::cerr << "vlangc test: 未知选项 " << a << "（可用：-run 名字片段、-v、-timeout 秒、-I 目录、-D 名字=值、-g、-O）\n";
            return 2;
        } else {
            roots.push_back(a);
        }
    }
    if (roots.empty()) roots.push_back(".");
    std::vector<fs::path> files;
    for (const auto& r : roots) collect(r, files);
    std::sort(files.begin(), files.end());
    if (files.empty()) {
        std::cout << "没有找到测试文件（*_test.vl）\n";
        return 0;
    }

    int passed = 0, failed = 0;
    const auto start = std::chrono::steady_clock::now();
    const fs::path tmpDir = fs::temp_directory_path() / ("vlangc_test_" + std::to_string(getpid()));
    fs::create_directories(tmpDir);
    for (const auto& file : files) {
        const std::string shown = file.lexically_normal().string();
        const fs::path binary = tmpDir / (file.stem().string() + "_" + std::to_string(passed + failed));
        std::vector<std::string> build{ vlangc, "--test-harness", file.string(), "-o", binary.string() };
        build.insert(build.end(), passthrough.begin(), passthrough.end());
        build.push_back("-I");
        build.push_back(".");
        Outcome compiled = capture(build, 600);
        if (compiled.status != 0) {
            std::cout << "FAIL " << shown << "（编译失败）\n" << indent(compiled.output);
            ++failed;
            continue;
        }
        Outcome listed = capture({ binary.string(), "--list" }, 30);
        std::istringstream names(listed.output);
        std::string name;
        int inFile = 0;
        while (std::getline(names, name)) {
            if (name.empty() || (!filter.empty() && name.find(filter) == std::string::npos)) continue;
            ++inFile;
            const auto t0 = std::chrono::steady_clock::now();
            Outcome run = capture({ binary.string(), name }, timeout);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            if (run.status == 0) {
                ++passed;
                std::cout << "ok   " << shown << " " << name << " (" << ms << " ms)\n";
                if (verbose && !run.output.empty()) std::cout << indent(run.output);
            } else {
                ++failed;
                std::string why = run.timedOut ? "超过 " + std::to_string(timeout) + " 秒，已结束" : run.status > 128 ? "被信号 " + std::to_string(run.status - 128) + " 终止" : "";
                std::cout << "FAIL " << shown << " " << name << (why.empty() ? "" : "（" + why + "）") << "\n" << indent(run.output);
            }
        }
        if (inFile == 0 && filter.empty()) std::cout << "     " << shown << " 中没有测试（func test_名字() -> error）\n";
        fs::remove(binary);
    }
    std::error_code ec;
    fs::remove_all(tmpDir, ec);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    std::cout << (failed ? "FAIL" : "PASS") << "：" << passed << " 个通过，" << failed << " 个失败（" << ms << " ms）\n";
    return failed ? 1 : 0;
}
