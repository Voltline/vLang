#pragma once
#include <string>
#include <unordered_map>

// 条件编译（@if）的编译期配置与求值
struct ComptimeEnv {
    std::unordered_map<std::string, std::string> values;
};

inline ComptimeEnv& comptimeEnv()
{
    static ComptimeEnv env;
    return env;
}

inline void resetComptimeEnv()
{
    comptimeEnv().values.clear();
}

inline void setComptimeDefine(const std::string& key, const std::string& value)
{
    comptimeEnv().values[key] = value;
}

inline void setComptimeFlag(const std::string& key, bool enabled = true)
{
    comptimeEnv().values[key] = enabled ? "true" : "false";
}

inline void setComptimeTargetTriple(const std::string& triple)
{
    std::string os = "unknown";
    if (triple.find("vos") != std::string::npos) os = "vos";
    else if (triple.find("darwin") != std::string::npos || triple.find("macos") != std::string::npos) os = "macos";
    else if (triple.find("linux") != std::string::npos) os = "linux";
    else if (triple.find("windows") != std::string::npos || triple.find("win32") != std::string::npos) os = "windows";

    std::string arch = "unknown";
    if (triple.find("riscv64") != std::string::npos) arch = "riscv64";
    else if (triple.find("aarch64") != std::string::npos || triple.find("arm64") != std::string::npos) arch = "aarch64";
    else if (triple.find("x86_64") != std::string::npos || triple.find("amd64") != std::string::npos) arch = "x86_64";

    setComptimeDefine("os", os);
    setComptimeDefine("arch", arch);
    setComptimeDefine("endian", "little");
    setComptimeDefine("target", triple);
}

inline std::string getComptimeValue(const std::string& key)
{
    auto& vals = comptimeEnv().values;
    auto it = vals.find(key);
    return it != vals.end() ? it->second : "";
}

inline bool evalComptimeFlag(const std::string& key)
{
    auto& vals = comptimeEnv().values;
    auto it = vals.find(key);
    if (it == vals.end()) return false;
    return !it->second.empty() && it->second != "0" && it->second != "false";
}

inline bool evalComptimeEq(const std::string& key, const std::string& expected)
{
    auto& vals = comptimeEnv().values;
    auto it = vals.find(key);
    return it != vals.end() && it->second == expected;
}
