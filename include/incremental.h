#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace llvm {
class Module;
}
struct Program;

// 增量编译：把整个程序的 LLVM 模块按源文件拆开，每个源文件一个模块。
// 归属于某个源文件的函数只在它的模块里定义，其他模块里是外部声明；
// 没有归属的辅助代码（析构、类型描述、字符串……）在用到它的模块里各有一份，
// 需要按地址区分的类型描述和接口标识合并为一份（linkonce_odr）。
struct SplitPart {
    std::string name;                    // 源文件对应的模块名，主程序为 "main"
    std::unique_ptr<llvm::Module> module;
};

// 失败时返回 false，error 说明原因（调用方退回整体编译）
bool splitModule(llvm::Module& whole, const Program& program, std::vector<SplitPart>& parts, std::string& error);

// 按内容缓存目标文件：键是拆分后模块的 IR 与后端命令。返回各模块的目标文件，失败时返回 false
struct ObjectCache {
    std::string dir;                     // 缓存目录
    std::vector<std::string> compileArgs; // clang 与选项（不含输入输出）
    std::string salt;                    // 编译器版本等
    bool verbose = false;
    int rebuilt = 0;
};
bool buildObjects(ObjectCache& cache, std::vector<SplitPart>& parts, std::vector<std::string>& objects);

// 缓存目录：--cache-dir，其次 VLANG_CACHE（off 表示不用缓存），再次 $XDG_CACHE_HOME/vlang 或 ~/.cache/vlang
std::string defaultCacheDir();

// 模块接口元数据（vlm 格式第 1 版）：每个源文件的 pub 声明、依赖与接口哈希，JSON
std::string moduleInterfaces(const Program& program);
