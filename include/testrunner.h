#pragma once

#include <string>
#include <vector>

struct Program;

// vlangc test [选项] [文件或目录...]：运行 *_test.vl 中的 func test_名字() -> error
int runTests(const std::string& vlangc, const std::vector<std::string>& args);
// 为测试文件生成 main 的源码；tests 收到测试名。测试文件不合规时 problem 非空
std::string makeTestMain(const Program& program, std::vector<std::string>& tests, std::string& problem);
