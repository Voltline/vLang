#pragma once

#include <string>
#include <vector>

// vlangc lsp [-I 目录...]：在标准输入输出上运行语言服务器
int runLanguageServer(const std::vector<std::string>& args, const std::string& version);
