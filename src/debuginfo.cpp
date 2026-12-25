// DWARF 调试信息：编译单元、函数、行号与局部变量。类型按 ABI v1 的内存表示描述，
// 所以调试器里可以展开对象字段、字符串的 data、span 的 ptr/len
#include "debuginfo.h"

#include <filesystem>
#include <memory>
#include <unordered_map>
#include <vector>

#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>

#include "codegen_utils.h"
#include "errorReporter.h"

namespace {

struct FunctionFrame {
    llvm::DISubprogram* subprogram;
    llvm::DebugLoc savedLocation;
};

struct DebugState {
    std::unique_ptr<llvm::DIBuilder> builder;
    llvm::DICompileUnit* unit = nullptr;
    llvm::Module* module = nullptr;
    std::unordered_map<int, llvm::DIFile*> files;
    std::unordered_map<std::string, llvm::DIType*> types;
    std::vector<FunctionFrame> frames;
};

std::unique_ptr<DebugState> state;

llvm::DIFile* fileFor(int fileId)
{
    auto it = state->files.find(fileId);
    if (it != state->files.end()) return it->second;
    std::string name = fileId >= 0 ? sourceFileName(fileId) : std::string("<builtin>");
    std::error_code ec;
    std::filesystem::path path = std::filesystem::absolute(name, ec);
    if (ec) path = name;
    llvm::DIFile* file = state->builder->createFile(path.filename().string(), path.parent_path().string());
    state->files[fileId] = file;
    return file;
}

const llvm::DataLayout& layout() { return state->module->getDataLayout(); }

llvm::DIType* basic(const std::string& name, uint64_t bits, unsigned encoding)
{
    const std::string key = "basic:" + name;
    if (auto it = state->types.find(key); it != state->types.end()) return it->second;
    return state->types[key] = state->builder->createBasicType(name, bits, encoding);
}

llvm::DIType* pointerTo(llvm::DIType* pointee, const std::string& name = "")
{
    return state->builder->createPointerType(pointee, 64, 0, std::nullopt, name);
}

llvm::DIType* voidPointer() { return pointerTo(nullptr); }

llvm::DIType* typeFor(const TypeInfo& type);

// 按 LLVM 结构的布局描述字段
llvm::DICompositeType* structFor(const std::string& name, llvm::StructType* structTy,
                                 const std::vector<std::pair<std::string, TypeInfo>>& fields, bool isUnion)
{
    const std::string key = "struct:" + name;
    if (auto it = state->types.find(key); it != state->types.end()) return llvm::cast<llvm::DICompositeType>(it->second);
    llvm::DIFile* file = fileFor(-1);
    const bool sized = structTy && !structTy->isOpaque();
    const uint64_t bits = sized ? layout().getTypeAllocSizeInBits(structTy) : 0;
    const uint32_t align = sized ? layout().getABITypeAlign(structTy).value() * 8 : 0;
    // 先放入缓存再填字段：字段可能指回自己（链表节点）
    llvm::DICompositeType* composite = isUnion
        ? state->builder->createUnionType(state->unit, name, file, 0, bits, align, llvm::DINode::FlagZero, {})
        : state->builder->createStructType(state->unit, name, file, 0, bits, align, llvm::DINode::FlagZero, nullptr, {});
    state->types[key] = composite;
    if (!sized) return composite;
    const llvm::StructLayout* sl = isUnion ? nullptr : layout().getStructLayout(structTy);
    std::vector<llvm::Metadata*> members;
    for (size_t i = 0; i < fields.size() && (isUnion || i < structTy->getNumElements()); ++i) {
        llvm::DIType* fieldType = typeFor(fields[i].second);
        llvm::Type* llvmField = isUnion ? typeInfoToLLVMValueType(fields[i].second, state->module->getContext())
                                        : structTy->getElementType(static_cast<unsigned>(i));
        const uint64_t fieldBits = llvmField && llvmField->isSized() ? layout().getTypeAllocSizeInBits(llvmField) : 64;
        const uint64_t offset = sl ? sl->getElementOffsetInBits(static_cast<unsigned>(i)) : 0;
        members.push_back(state->builder->createMemberType(composite, fields[i].first, file, 0, fieldBits, 0, offset,
                                                           llvm::DINode::FlagZero, fieldType));
    }
    state->builder->replaceArrays(composite, state->builder->getOrCreateArray(members));
    return composite;
}

llvm::DIType* stringType()
{
    const std::string key = "string";
    if (auto it = state->types.find(key); it != state->types.end()) return it->second;
    // 字符串引用指向载荷 { u64 len; u64 cap; char data[] }
    llvm::DIFile* file = fileFor(-1);
    llvm::DIType* u64 = basic("u64", 64, llvm::dwarf::DW_ATE_unsigned);
    llvm::DIType* ch = basic("char", 8, llvm::dwarf::DW_ATE_signed_char);
    auto* payload = state->builder->createStructType(state->unit, "string", file, 0, 128, 64, llvm::DINode::FlagZero,
                                                     nullptr, {});
    llvm::Metadata* range = state->builder->getOrCreateSubrange(0, int64_t(-1));
    llvm::DIType* data = state->builder->createArrayType(0, 8, ch, state->builder->getOrCreateArray({ range }));
    std::vector<llvm::Metadata*> members{
        state->builder->createMemberType(payload, "len", file, 0, 64, 64, 0, llvm::DINode::FlagZero, u64),
        state->builder->createMemberType(payload, "cap", file, 0, 64, 64, 64, llvm::DINode::FlagZero, u64),
        state->builder->createMemberType(payload, "data", file, 0, 0, 8, 128, llvm::DINode::FlagZero, data),
    };
    state->builder->replaceArrays(payload, state->builder->getOrCreateArray(members));
    return state->types[key] = pointerTo(payload, "string");
}

llvm::DIType* spanType(const TypeInfo& type)
{
    const std::string name = describeType(type);
    const std::string key = "span:" + name;
    if (auto it = state->types.find(key); it != state->types.end()) return it->second;
    llvm::DIFile* file = fileFor(-1);
    auto* composite = state->builder->createStructType(state->unit, name, file, 0, 192, 64, llvm::DINode::FlagZero,
                                                       nullptr, {});
    state->types[key] = composite;
    std::vector<llvm::Metadata*> members{
        state->builder->createMemberType(composite, "ptr", file, 0, 64, 64, 0, llvm::DINode::FlagZero,
                                         pointerTo(typeFor(spanElemType(type)))),
        state->builder->createMemberType(composite, "len", file, 0, 64, 64, 64, llvm::DINode::FlagZero,
                                         basic("u64", 64, llvm::dwarf::DW_ATE_unsigned)),
        state->builder->createMemberType(composite, "owner", file, 0, 64, 64, 128, llvm::DINode::FlagZero, voidPointer()),
    };
    state->builder->replaceArrays(composite, state->builder->getOrCreateArray(members));
    return composite;
}

llvm::DIType* typeFor(const TypeInfo& type)
{
    if (type.isVoid && type.pointerLevel == 0) return nullptr;
    if (type.kind == SymbolKind::Float || type.isFloat) {
        return type.floatBits == 64 ? basic("f64", 64, llvm::dwarf::DW_ATE_float) : basic("f32", 32, llvm::dwarf::DW_ATE_float);
    }
    if (type.kind == SymbolKind::Int && type.pointerLevel == 0) {
        const int bits = type.intBits ? type.intBits : 32;
        if (bits == 1) return basic("bool", 8, llvm::dwarf::DW_ATE_boolean);
        if (bits == 8 && type.isUnsigned) return basic("byte", 8, llvm::dwarf::DW_ATE_unsigned_char);
        const std::string name = std::string(type.isUnsigned ? "u" : "i") + std::to_string(bits);
        return basic(name, static_cast<uint64_t>(bits), type.isUnsigned ? llvm::dwarf::DW_ATE_unsigned : llvm::dwarf::DW_ATE_signed);
    }
    if (isStringType(type)) return stringType();
    if (isSpanType(type)) return spanType(type);
    if (type.kind == SymbolKind::Enum && type.pointerLevel == 0 && !isTaggedEnumType(type)) {
        return state->builder->createTypedef(basic("i32", 32, llvm::dwarf::DW_ATE_signed), type.className, fileFor(-1), 0,
                                             state->unit);
    }
    if (type.kind == SymbolKind::Array && type.pointerLevel == 0 && !type.dims.empty()) {
        llvm::DIType* elem = typeFor(arrayElemType(type));
        llvm::Type* llvmTy = typeInfoToLLVMValueType(type, state->module->getContext());
        std::vector<llvm::Metadata*> ranges;
        for (int64_t d : type.dims) ranges.push_back(state->builder->getOrCreateSubrange(0, d));
        const uint64_t bits = llvmTy && llvmTy->isSized() ? layout().getTypeAllocSizeInBits(llvmTy) : 0;
        return state->builder->createArrayType(bits, 0, elem, state->builder->getOrCreateArray(ranges));
    }
    if (type.kind == SymbolKind::Class && !type.className.empty() && !isFuncValueType(type) && !isTupleType(type)
        && !interfaceMethods.count(type.className)) {
        auto layoutIt = classFieldLayouts.find(type.className);
        auto structIt = classStructTypes.find(type.className);
        if (layoutIt != classFieldLayouts.end() && structIt != classStructTypes.end()) {
            llvm::DICompositeType* composite = structFor(type.className, structIt->second, layoutIt->second,
                                                         unionTypeNames.count(type.className) > 0);
            // class 的值是指向载荷的引用；struct 与 union 按值存放
            return type.pointerLevel == 0 ? static_cast<llvm::DIType*>(composite) : pointerTo(composite, type.className);
        }
    }
    // 其他类型（容器、函数值、接口、weak、裸指针等）：按大小描述
    llvm::Type* llvmTy = typeInfoToLLVMValueType(type, state->module->getContext());
    if (llvmTy && llvmTy->isPointerTy()) {
        return state->builder->createTypedef(voidPointer(), describeType(type), fileFor(-1), 0, state->unit);
    }
    const uint64_t bits = llvmTy && llvmTy->isSized() ? layout().getTypeAllocSizeInBits(llvmTy) : 64;
    return basic(describeType(type), bits, llvm::dwarf::DW_ATE_unsigned);
}

} // namespace

void debugInit(llvm::Module& module, const std::string& mainFile, bool optimized)
{
    state = std::make_unique<DebugState>();
    state->module = &module;
    state->builder = std::make_unique<llvm::DIBuilder>(module);
    std::error_code ec;
    std::filesystem::path path = std::filesystem::absolute(mainFile, ec);
    if (ec) path = mainFile;
    llvm::DIFile* file = state->builder->createFile(path.filename().string(), path.parent_path().string());
    // DWARF 没有 vLang 的语言代码；C 让 gdb 和 lldb 都能按名字查看变量和字段
    state->unit = state->builder->createCompileUnit(llvm::dwarf::DW_LANG_C11, file, "vlangc", optimized, "", 0);
    module.addModuleFlag(llvm::Module::Warning, "Debug Info Version", llvm::DEBUG_METADATA_VERSION);
    module.addModuleFlag(llvm::Module::Warning, "Dwarf Version", 4);
}

bool debugEnabled() { return state != nullptr; }

void debugBeginFunction(CodeGenContext& ctx, llvm::Function* function, const ASTNode* origin, const std::string& name)
{
    if (!state) return;
    const int line = origin ? origin->lineno : 0;
    llvm::DIFile* file = fileFor(origin ? origin->fileId : -1);
    auto* subroutine = state->builder->createSubroutineType(state->builder->getOrCreateTypeArray({}));
    llvm::DISubprogram* sp = state->builder->createFunction(
        // 只写 vLang 里的名字：有链接名时 gdb 会显示链接名（vl.sq），而不是 sq
        file, name.empty() ? function->getName() : llvm::StringRef(name), name.empty() ? function->getName() : "", file,
        static_cast<unsigned>(line), subroutine, static_cast<unsigned>(line), llvm::DINode::FlagPrototyped,
        llvm::DISubprogram::SPFlagDefinition);
    function->setSubprogram(sp);
    state->frames.push_back({ sp, ctx.builder.getCurrentDebugLocation() });
    // 参数存入栈槽等序言指令不带行号（收尾时记为第 0 行），调试器在函数名上停下时会跳过它们，
    // 这时参数已经可以查看
    ctx.builder.SetCurrentDebugLocation(llvm::DebugLoc());
}

void debugEndFunction(CodeGenContext& ctx)
{
    if (!state || state->frames.empty()) return;
    ctx.builder.SetCurrentDebugLocation(state->frames.back().savedLocation);
    state->frames.pop_back();
}

void debugSetLocation(CodeGenContext& ctx, const ASTNode& node)
{
    if (!state || state->frames.empty() || node.lineno <= 0) return;
    llvm::DISubprogram* sp = state->frames.back().subprogram;
    ctx.builder.SetCurrentDebugLocation(llvm::DILocation::get(ctx.context, static_cast<unsigned>(node.lineno),
                                                              static_cast<unsigned>(node.column), sp));
}

void debugDeclareVariable(CodeGenContext& ctx, const std::string& name, llvm::Value* storage, const TypeInfo& type,
                          const ASTNode* node, unsigned argNo)
{
    if (!state || state->frames.empty() || !storage || name.empty() || name == "_") return;
    if (!llvm::isa<llvm::AllocaInst>(storage)) return;
    llvm::DIType* diType = typeFor(type);
    if (!diType) return;
    llvm::DISubprogram* sp = state->frames.back().subprogram;
    const unsigned line = node && node->lineno > 0 ? static_cast<unsigned>(node->lineno) : sp->getLine();
    llvm::DIFile* file = node ? fileFor(node->fileId) : sp->getFile();
    llvm::DILocalVariable* var = argNo
        ? state->builder->createParameterVariable(sp, name, argNo, file, line, diType, true)
        : state->builder->createAutoVariable(sp, name, file, line, diType, true);
    auto* loc = llvm::DILocation::get(ctx.context, line, node ? static_cast<unsigned>(node->column) : 0, sp);
    state->builder->insertDeclare(storage, var, state->builder->createExpression(), loc, ctx.builder.GetInsertBlock());
}

void debugFinalize(llvm::Module& module)
{
    if (!state) return;
    // 在一个函数体中途生成的辅助函数（类型描述的字段函数、比较函数等）没有自己的 subprogram，
    // 它们的指令会带上外层函数的位置：去掉这些位置，或者改成本函数的位置
    for (llvm::Function& function : module) {
        llvm::DISubprogram* sp = function.getSubprogram();
        for (llvm::BasicBlock& block : function) {
            for (llvm::Instruction& inst : block) {
                const llvm::DebugLoc& loc = inst.getDebugLoc();
                if (!sp) {
                    if (loc) inst.setDebugLoc(llvm::DebugLoc());
                    continue;
                }
                if (!loc || loc->getScope()->getSubprogram() != sp) {
                    inst.setDebugLoc(llvm::DILocation::get(module.getContext(), loc && loc->getScope()->getSubprogram() == sp
                                                                                    ? loc.getLine() : 0, 0, sp));
                }
            }
        }
    }
    state->builder->finalize();
    state.reset();
}
