#pragma once

// DWARF 调试信息（vlangc -g）。未启用时这些函数什么都不做
#include <string>

#include "ast.h"

namespace llvm {
class AllocaInst;
class Function;
class Module;
class Value;
}

// 在生成代码之前调用：建立编译单元
void debugInit(llvm::Module& module, const std::string& mainFile, bool optimized);
bool debugEnabled();
// 函数体开始与结束（可以嵌套：嵌套函数、闭包、spawn 块在外层函数体中生成）
void debugBeginFunction(CodeGenContext& ctx, llvm::Function* function, const ASTNode* origin, const std::string& name);
void debugEndFunction(CodeGenContext& ctx);
// 之后生成的指令属于这个节点所在的源码位置
void debugSetLocation(CodeGenContext& ctx, const ASTNode& node);
// 局部变量与参数（argNo 从 1 开始，0 表示局部变量）
void debugDeclareVariable(CodeGenContext& ctx, const std::string& name, llvm::Value* storage, const TypeInfo& type,
                          const ASTNode* node, unsigned argNo = 0);
// 生成结束后调用：修正不属于本函数的位置，写出调试信息
void debugFinalize(llvm::Module& module);
