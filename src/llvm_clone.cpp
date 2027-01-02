/*
 * 复制一个 LLVM 函数（@dispatch 每个 CPU 扩展一份）。
 *
 * 单独一个翻译单元、用 -fno-rtti 编译：llvm::ValueToValueMapTy 会实例化 CallbackVH 的虚表，
 * 需要它的 typeinfo，而 vOS 上的 LLVM 不带 RTTI。这里不用 dynamic_cast，也不碰 AST。
 */
#include <llvm/IR/Function.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/ValueMapper.h>

llvm::Function* vlangCloneFunction(llvm::Function* f)
{
    llvm::ValueToValueMapTy map;
    return llvm::CloneFunction(f, map);
}
