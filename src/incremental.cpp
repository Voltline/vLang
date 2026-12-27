// 增量编译：按源文件拆分 LLVM 模块、按内容缓存目标文件、模块接口元数据
#include "incremental.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <thread>

#include <sys/wait.h>
#include <unistd.h>

#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/Transforms/Utils/Cloning.h"

#include "ast.h"
#include "codegen_utils.h"
#include "errorReporter.h"

namespace fs = std::filesystem;

namespace {

std::string sha256(const std::string& text)
{
    llvm::SHA256 hasher;
    hasher.update(text);
    auto digest = hasher.final();
    return llvm::toHex(digest, true);
}

// 每个源文件（fileId）对应的模块名
std::map<int, std::string> fileModules(const Program& program)
{
    std::map<int, std::string> names{ { program.fileId, "main" } };
    for (const auto& module : program.modules) {
        names.emplace(module->fileId, module->moduleName.empty() ? "module" + std::to_string(module->fileId) : module->moduleName);
    }
    return names;
}

// 需要按地址区分的共用定义：类型描述、接口标识；以及可变的全局变量
bool needsSingleCopy(const llvm::GlobalValue& gv)
{
    const llvm::StringRef name = gv.getName();
    if (name.empty()) return false;
    if (name.starts_with("__vlang_type.") || name.starts_with("__vlang_iface.") || name.starts_with("__vlang_valtype.")
        || name.starts_with("__vlang_plain.")) {
        return true;
    }
    auto* var = llvm::dyn_cast<llvm::GlobalVariable>(&gv);
    return var && !var->isConstant();
}

// 删掉没人用的本地定义与声明，直到不再变化
void removeUnused(llvm::Module& module)
{
    bool changed = true;
    while (changed) {
        changed = false;
        std::vector<llvm::GlobalValue*> values;
        for (auto& gv : module.global_values()) values.push_back(&gv);
        for (llvm::GlobalValue* gv : values) {
            if (gv->getName() == "main" || gv->getName().starts_with("llvm.")) continue;
            gv->removeDeadConstantUsers();
            if (!gv->use_empty()) continue;
            if (gv->hasLocalLinkage() || gv->hasLinkOnceLinkage() || gv->isDeclaration()) {
                gv->eraseFromParent();
                changed = true;
            }
        }
    }
}

} // namespace

bool splitModule(llvm::Module& whole, const Program& program, std::vector<SplitPart>& parts, std::string& error)
{
    const auto names = fileModules(program);
    // 定义的归属：生成函数体时记录的源文件；main 属于主程序；其余有外部链接的定义也放在主程序
    std::map<std::string, int> owners;
    for (auto& gv : whole.global_values()) {
        if (gv.isDeclaration() || gv.getName().empty()) continue;
        auto it = globalOwners.find(&gv);
        if (it != globalOwners.end() && names.count(it->second)) owners[gv.getName().str()] = it->second;
        else if (!gv.hasLocalLinkage() && !needsSingleCopy(gv)) owners[gv.getName().str()] = program.fileId;
    }
    std::set<int> files{ program.fileId };
    for (const auto& [name, file] : owners) files.insert(file);

    const llvm::Triple triple(whole.getTargetTriple());
    const bool comdats = triple.isOSBinFormatELF() || triple.isOSBinFormatCOFF();
    for (int file : files) {
#ifdef VOS_NATIVE_DRIVER
        // Native vOS uses llc directly and its LLVM is built without RTTI.
        // Avoid instantiating CallbackVH via ValueToValueMapTy there.
        auto part = llvm::CloneModule(whole);
#else
        // Materialize foreign functions as declarations. Keep shared helpers and
        // globals intact: their initializers and linkage are handled below.
        llvm::ValueToValueMapTy values;
        auto part = llvm::CloneModule(whole, values, [&](const llvm::GlobalValue* gv) {
            if (!llvm::isa<llvm::Function>(gv) || gv->getName().starts_with("llvm.")) return true;
            auto owner = owners.find(gv->getName().str());
            return owner == owners.end() || owner->second == file;
        });
#endif
        for (auto& gv : part->global_values()) {
            if (gv.getName().starts_with("llvm.")) continue;
            if (gv.isDeclaration()) {
                if (owners.count(gv.getName().str())) {
                    auto* original = whole.getNamedValue(gv.getName());
                    if (original->hasLocalLinkage()) gv.setVisibility(llvm::GlobalValue::HiddenVisibility);
                    if (auto* obj = llvm::dyn_cast<llvm::GlobalObject>(&gv)) {
                        obj->setComdat(nullptr);
                        obj->setSection("");
                    }
                }
                continue;
            }
            auto it = owners.find(gv.getName().str());
            if (it != owners.end()) {
                const bool local = gv.hasLocalLinkage();
                if (it->second != file) {
                    if (auto* fn = llvm::dyn_cast<llvm::Function>(&gv)) {
                        fn->deleteBody();
                    } else if (auto* var = llvm::dyn_cast<llvm::GlobalVariable>(&gv)) {
                        var->setInitializer(nullptr);
                    } else {
                        error = "不支持拆分的全局值：" + gv.getName().str();
                        return false;
                    }
                    if (auto* object = llvm::dyn_cast<llvm::GlobalObject>(&gv)) {
                        object->setComdat(nullptr);
                        object->setSection("");
                    }
                    gv.setLinkage(llvm::GlobalValue::ExternalLinkage);
                }
                // 其他模块要按名字找到它：本地定义改为对外可见（只在本程序内）
                if (local) {
                    gv.setLinkage(llvm::GlobalValue::ExternalLinkage);
                    gv.setVisibility(llvm::GlobalValue::HiddenVisibility);
                }
            } else if (needsSingleCopy(gv)) {
                gv.setLinkage(llvm::GlobalValue::LinkOnceODRLinkage);
                gv.setVisibility(llvm::GlobalValue::HiddenVisibility);
                if (auto* object = llvm::dyn_cast<llvm::GlobalObject>(&gv); object && comdats) {
                    object->setComdat(part->getOrInsertComdat(gv.getName()));
                }
            }
            // 其余共用的本地定义（析构、字符串……）保持本地：每个用到它的模块各有一份
        }
        removeUnused(*part);
        // 本地全局变量的名字由 LLVM 按整个程序编号：改为按本模块的顺序编号，让缓存不受其他文件影响
        int index = 0;
        std::vector<llvm::GlobalVariable*> locals;
        for (auto& var : part->globals()) {
            if (var.hasLocalLinkage() && !var.getName().starts_with("llvm.")) locals.push_back(&var);
        }
        for (auto* var : locals) var->setName("");
        for (auto* var : locals) var->setName(".l" + std::to_string(index++));

        std::string problems;
        llvm::raw_string_ostream os(problems);
        if (llvm::verifyModule(*part, &os)) {
            error = names.at(file) + "：" + problems.substr(0, 2000);
            return false;
        }
        part->setModuleIdentifier(names.at(file));
        parts.push_back({ names.at(file), std::move(part) });
    }
    return true;
}

std::string defaultCacheDir()
{
    if (const char* env = std::getenv("VLANG_CACHE")) {
        if (std::string(env) == "off" || !*env) return "";
        return env;
    }
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) return (fs::path(xdg) / "vlang").string();
    if (const char* home = std::getenv("HOME"); home && *home) return (fs::path(home) / ".cache" / "vlang").string();
    return "";
}

namespace {

// 并行运行命令，最多 jobs 个同时运行；返回失败的个数
int runParallel(const std::vector<std::vector<std::string>>& commands, unsigned jobs, bool verbose)
{
    size_t next = 0;
    int running = 0, failed = 0;
    while (next < commands.size() || running > 0) {
        while (next < commands.size() && running < static_cast<int>(jobs)) {
            const auto& cmd = commands[next++];
            if (verbose) {
                std::cerr << "[vlangc]";
                for (const auto& a : cmd) std::cerr << ' ' << a;
                std::cerr << '\n';
            }
            pid_t pid = fork();
            if (pid == 0) {
                std::vector<char*> argv;
                for (const auto& a : cmd) argv.push_back(const_cast<char*>(a.c_str()));
                argv.push_back(nullptr);
                execvp(argv[0], argv.data());
                _exit(127);
            }
            if (pid < 0) {
                ++failed;
                continue;
            }
            ++running;
        }
        int status = 0;
        if (running > 0 && wait(&status) > 0) {
            --running;
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) ++failed;
        }
    }
    return failed;
}

// 删除 14 天没用过的缓存，每天最多检查一次
void pruneCache(const fs::path& dir)
{
    std::error_code ec;
    const fs::path stamp = dir / "last-prune";
    const auto now = fs::file_time_type::clock::now();
    if (fs::exists(stamp, ec) && now - fs::last_write_time(stamp, ec) < std::chrono::hours(24)) return;
    std::ofstream(stamp).put('\n');
    for (auto it = fs::directory_iterator(dir / "obj", ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        if (now - fs::last_write_time(it->path(), ec) > std::chrono::hours(24 * 14)) fs::remove(it->path(), ec);
    }
}

} // namespace

bool buildObjects(ObjectCache& cache, std::vector<SplitPart>& parts, std::vector<std::string>& objects)
{
    const fs::path objDir = fs::path(cache.dir) / "obj";
    std::error_code ec;
    fs::create_directories(objDir, ec);
    if (ec) return false;
    pruneCache(cache.dir);

    std::string commandKey;
    for (const auto& a : cache.compileArgs) commandKey += a + '\n';
    std::vector<std::vector<std::string>> commands;
    std::vector<std::pair<fs::path, fs::path>> pending; // 临时目标文件 -> 缓存位置
    std::vector<fs::path> irFiles;
    const std::string tag = std::to_string(getpid());
    for (size_t i = 0; i < parts.size(); ++i) {
        std::string ir;
        llvm::raw_string_ostream os(ir);
        parts[i].module->print(os, nullptr);
        os.flush();
        const std::string key = sha256(cache.salt + '\n' + commandKey + ir);
        const fs::path object = objDir / (key + ".o");
        objects.push_back(object.string());
        if (fs::exists(object, ec)) {
            fs::last_write_time(object, fs::file_time_type::clock::now(), ec); // 记录最近一次使用
            continue;
        }
        const fs::path llFile = objDir / (key + "." + tag + ".ll");
        const fs::path tmpObject = objDir / (key + "." + tag + ".o");
        {
            std::ofstream out(llFile, std::ios::binary);
            out << ir;
            if (!out) return false;
        }
        std::vector<std::string> cmd = cache.compileArgs;
        cmd.insert(cmd.end(), { "-c", llFile.string(), "-o", tmpObject.string() });
        commands.push_back(std::move(cmd));
        pending.emplace_back(tmpObject, object);
        irFiles.push_back(llFile);
    }
    const unsigned jobs = std::max(1u, std::thread::hardware_concurrency());
    const int failed = runParallel(commands, jobs, cache.verbose);
    for (const auto& ll : irFiles) fs::remove(ll, ec);
    if (failed) {
        for (const auto& [tmp, final] : pending) fs::remove(tmp, ec);
        return false;
    }
    for (const auto& [tmp, final] : pending) {
        fs::rename(tmp, final, ec); // 同目录内改名是原子的：并发的编译不会看到写了一半的文件
        if (ec) return false;
    }
    cache.rebuilt = static_cast<int>(pending.size());
    return true;
}

// ===== 模块接口元数据 =====

namespace {

std::string jsonString(const std::string& s)
{
    std::string out = "\"";
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                snprintf(buf, sizeof buf, "\\u%04x", c);
                out += buf;
            } else {
                out += static_cast<char>(c);
            }
        }
    }
    return out + "\"";
}

std::string shortName(const std::string& name)
{
    const size_t dot = name.rfind('.');
    return dot == std::string::npos ? name : name.substr(dot + 1);
}

std::string paramsText(const ParamList* params)
{
    std::string text = "(";
    if (params) {
        for (size_t i = 0; i < params->params.size(); ++i) {
            if (i) text += ", ";
            text += params->params[i]->ident + ": " + describeType(params->params[i]->type);
        }
    }
    return text + ")";
}

std::string returnText(const TypeInfo& type)
{
    return type.isVoid && type.pointerLevel == 0 ? "" : " -> " + describeType(type);
}

} // namespace

std::string moduleInterfaces(const Program& program)
{
    std::vector<const Program*> files{ &program };
    for (const auto& module : program.modules) files.push_back(module.get());
    std::string out = "{\n  \"format\": \"vlm\",\n  \"version\": 1,\n  \"abi\": 1,\n  \"modules\": [";
    bool firstModule = true;
    for (const Program* file : files) {
        // 公开声明，每条一行签名
        std::vector<std::pair<std::string, std::string>> decls; // 种类，签名
        for (const auto& f : file->functions) {
            if (!f->isPub) continue;
            std::string generics;
            for (size_t i = 0; i < f->typeParams.size(); ++i) generics += (i ? ", " : "<") + f->typeParams[i].className;
            if (!generics.empty()) generics += ">";
            decls.push_back({ "func", "func " + f->name->ident + generics + paramsText(f->params.get()) + returnText(f->returnType) });
        }
        for (const auto& f : file->externFuncs) {
            if (f->isPub) decls.push_back({ "extern", "extern func " + f->name->ident });
        }
        for (const auto& c : file->classes) {
            if (!c->isPub) continue;
            std::string kind = c->isUnion ? "union" : c->isStruct ? "struct" : "class";
            std::string sig = kind + " " + shortName(c->name->ident);
            for (size_t i = 0; i < c->typeParams.size(); ++i) sig += (i ? ", " : "<") + c->typeParams[i].className + (i + 1 == c->typeParams.size() ? ">" : "");
            if (c->baseClass) sig += " extends " + c->baseClass->ident;
            for (size_t i = 0; i < c->interfaces.size(); ++i) sig += (i ? ", " : " implements ") + c->interfaces[i]->ident;
            sig += " {";
            for (const auto& field : c->fields) sig += " let " + field->name->ident + ": " + describeType(field->type) + ";";
            for (const auto& m : c->methods) sig += " func " + m->name->ident + paramsText(m->params.get()) + returnText(m->returnType) + ";";
            decls.push_back({ kind, sig + " }" });
        }
        for (const auto& e : file->enums) {
            if (!e->isPub) continue;
            std::string sig = "enum " + shortName(e->name) + " {";
            for (size_t i = 0; i < e->variants.size(); ++i) sig += (i ? ", " : " ") + e->variants[i].name;
            decls.push_back({ "enum", sig + " }" });
        }
        for (const auto& i : file->interfaces) {
            if (!i->isPub) continue;
            std::string sig = "interface " + shortName(i->name) + " {";
            for (const auto& m : i->methods) sig += " func " + m->name + paramsText(m->params.get()) + returnText(m->returnType) + ";";
            decls.push_back({ "interface", sig + " }" });
        }
        for (const auto& c : file->constDecls) {
            if (c->isPub) decls.push_back({ "const", "const " + c->name->ident });
        }
        std::string interfaceText;
        for (const auto& [kind, sig] : decls) interfaceText += sig + "\n";
        std::string source = sourceFileName(file->fileId);
        std::string sourceHash;
        if (std::ifstream in(source, std::ios::binary); in) {
            std::stringstream buf;
            buf << in.rdbuf();
            sourceHash = sha256(buf.str());
        }
        out += firstModule ? "\n" : ",\n";
        firstModule = false;
        out += "    {\n      \"name\": " + jsonString(file == &program ? "main" : file->moduleName) + ",\n";
        out += "      \"source\": " + jsonString(source) + ",\n";
        out += "      \"source_sha256\": " + jsonString(sourceHash) + ",\n";
        out += "      \"interface_sha256\": " + jsonString(sha256(interfaceText)) + ",\n";
        out += "      \"imports\": [";
        for (size_t i = 0; i < file->imports.size(); ++i) {
            out += (i ? ", " : "") + jsonString(file->imports[i].path);
        }
        out += "],\n      \"pub\": [";
        for (size_t i = 0; i < decls.size(); ++i) {
            out += (i ? ",\n        " : "\n        ") + std::string("{ \"kind\": ") + jsonString(decls[i].first)
                 + ", \"signature\": " + jsonString(decls[i].second) + " }";
        }
        out += decls.empty() ? "]\n    }" : "\n      ]\n    }";
    }
    return out + "\n  ]\n}\n";
}
