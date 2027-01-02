// arch.neon 与 arch.rvv：架构专用的向量指令（docs/reference/02-types.md 2.9.3）
//
// 每个函数在语义分析里是一个普通的内建函数（参数和返回值是 simd 类型），LLVM 名字为 vlang.arch.<模块>.<名字>；
// 第一次调用时在模块里生成这个名字的内部函数：alwaysinline，按需要的扩展编译，函数体调用对应的 LLVM intrinsic。
#include "ast.h"
#include "codegen_utils.h"
#include "comptime.h"
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/IntrinsicsAArch64.h>
#include <llvm/IR/IntrinsicsRISCV.h>
#include <llvm/IR/Module.h>
#include <deque>
#include <functional>

namespace {

TypeInfo elemOf(const std::string& name)
{
    TypeInfo t{ SymbolKind::Int, {}, 0 };
    if (name == "f32" || name == "f64") {
        t.kind = SymbolKind::Float;
        t.isFloat = true;
        t.floatBits = name == "f32" ? 32 : 64;
        return t;
    }
    t.isUnsigned = name[0] == 'u';
    t.intBits = std::stoi(name.substr(1));
    return t;
}

// "u8x16"：simd<u8, 16>；"u32x"：可伸缩的 simd<u32>；"mask32"：可伸缩 simd<u32> 的掩码；"int"
TypeInfo typeOf(const std::string& spec)
{
    if (spec == "int") {
        TypeInfo t{ SymbolKind::Int, {}, 0 };
        t.intBits = 64;
        return t;
    }
    if (spec.rfind("mask", 0) == 0) return simdMaskType(-(128 / std::stoi(spec.substr(4))));
    const size_t x = spec.find('x');
    const TypeInfo elem = elemOf(spec.substr(0, x));
    TypeInfo t{ SymbolKind::Simd, {}, 0 };
    t.typeParams.push_back(elem);
    const std::string lanes = spec.substr(x + 1);
    t.lanes = lanes.empty() ? -(128 / (elem.kind == SymbolKind::Float ? elem.floatBits : elem.intBits)) : std::stoi(lanes);
    return t;
}

using Body = std::function<llvm::Value*(llvm::IRBuilder<>&, llvm::Function*, llvm::Module&)>;

struct ArchFn {
    const char* module;   // neon、rvv
    const char* name;
    std::vector<const char*> params;
    const char* result;
    const char* feature;  // 需要的扩展（neon 总有）
    Body body;
};

llvm::Value* arg(llvm::Function* f, unsigned i) { return f->getArg(i); }

// 直接调用一个 intrinsic，参数依次是包装函数的参数
Body plain(llvm::Intrinsic::ID id, std::vector<int> overloads = { -1 })
{
    return [id, overloads](llvm::IRBuilder<>& b, llvm::Function* f, llvm::Module&) -> llvm::Value* {
        std::vector<llvm::Type*> types;
        for (int o : overloads) types.push_back(o < 0 ? f->getReturnType() : f->getArg(static_cast<unsigned>(o))->getType());
        std::vector<llvm::Value*> args;
        for (auto& a : f->args()) args.push_back(&a);
        return b.CreateIntrinsic(id, types, args);
    };
}

// RVV 的 intrinsic 最后带 vl：全部通道（-1 即 VLMAX）
llvm::Value* vlmax(llvm::IRBuilder<>& b) { return b.getInt64(static_cast<uint64_t>(-1)); }

Body rvvGather()
{
    return [](llvm::IRBuilder<>& b, llvm::Function* f, llvm::Module&) -> llvm::Value* {
        llvm::Type* t = f->getReturnType();
        return b.CreateIntrinsic(llvm::Intrinsic::riscv_vrgather_vv, { t, b.getInt64Ty() },
                                 { llvm::PoisonValue::get(t), arg(f, 0), arg(f, 1), vlmax(b) });
    };
}

// vslidedown：第 j 个通道取 v[j + n]，越界为 0；vslideup：前 n 个通道取 low，其余取 v[j - n]
Body rvvSlide(bool down)
{
    return [down](llvm::IRBuilder<>& b, llvm::Function* f, llvm::Module&) -> llvm::Value* {
        llvm::Type* t = f->getReturnType();
        llvm::Value* pass = down ? llvm::Constant::getNullValue(t) : arg(f, 0);
        llvm::Value* v = down ? arg(f, 0) : arg(f, 1);
        llvm::Value* n = down ? arg(f, 1) : arg(f, 2);
        // 策略 0：尾部与掩码都保留 passthru（vslidedown 越界的部分因此为 0）
        return b.CreateIntrinsic(down ? llvm::Intrinsic::riscv_vslidedown : llvm::Intrinsic::riscv_vslideup,
                                 { t, b.getInt64Ty() }, { pass, v, n, vlmax(b), b.getInt64(0) });
    };
}

Body compress()
{
    return [](llvm::IRBuilder<>& b, llvm::Function* f, llvm::Module&) -> llvm::Value* {
        // vcompress.vm：passthru 是 fill，打包之后的通道保留 fill（LLVM 18 没有通用的 vector.compress）
        llvm::Type* t = f->getReturnType();
        return b.CreateIntrinsic(llvm::Intrinsic::riscv_vcompress, { t, b.getInt64Ty() },
                                 { arg(f, 2), arg(f, 0), arg(f, 1), vlmax(b) });
    };
}

const std::vector<ArchFn>& table()
{
    using I = llvm::Intrinsic::ID;
    static const std::vector<ArchFn> fns = [] {
        std::vector<ArchFn> v{
            // ===== arch.neon =====
            { "neon", "tbl", { "u8x16", "u8x16" }, "u8x16", "neon", plain(llvm::Intrinsic::aarch64_neon_tbl1) },
            { "neon", "tbl2", { "u8x16", "u8x16", "u8x16" }, "u8x16", "neon", plain(llvm::Intrinsic::aarch64_neon_tbl2) },
            { "neon", "sdot", { "i32x4", "i8x16", "i8x16" }, "i32x4", "dotprod", plain(llvm::Intrinsic::aarch64_neon_sdot, { -1, 1 }) },
            { "neon", "udot", { "u32x4", "u8x16", "u8x16" }, "u32x4", "dotprod", plain(llvm::Intrinsic::aarch64_neon_udot, { -1, 1 }) },
            { "neon", "addp_f32", { "f32x4", "f32x4" }, "f32x4", "neon", plain(llvm::Intrinsic::aarch64_neon_faddp) },
            { "neon", "addp_i32", { "i32x4", "i32x4" }, "i32x4", "neon", plain(llvm::Intrinsic::aarch64_neon_addp) },
            { "neon", "mull_u8", { "u8x8", "u8x8" }, "u16x8", "neon", plain(llvm::Intrinsic::aarch64_neon_umull) },
            { "neon", "mull_i16", { "i16x4", "i16x4" }, "i32x4", "neon", plain(llvm::Intrinsic::aarch64_neon_smull) },
            { "neon", "qrdmulh_i16", { "i16x8", "i16x8" }, "i16x8", "neon", plain(llvm::Intrinsic::aarch64_neon_sqrdmulh) },
            { "neon", "rbit", { "u8x16" }, "u8x16", "neon", plain(llvm::Intrinsic::bitreverse) },
        };
        // ===== arch.rvv（可伸缩 simd<T>，在标了 "v" 的函数里用）=====
        for (const char* t : { "u8", "u16", "u32", "i32", "f32", "u64", "f64" }) {
            const std::string e = t;
            const std::string bits = e.substr(1);
            const std::string idx = "u" + bits + "x";
            static std::deque<std::string> names; // 名字要一直有效（deque 追加不移动已有元素）
            names.push_back("gather_" + e);
            names.push_back("slide_down_" + e);
            names.push_back("slide_up_" + e);
            names.push_back("compress_" + e);
            static std::deque<std::string> specs;
            specs.push_back(e + "x");
            specs.push_back(idx);
            specs.push_back("mask" + bits);
            const char* vt = specs[specs.size() - 3].c_str();
            const char* it = specs[specs.size() - 2].c_str();
            const char* mt = specs[specs.size() - 1].c_str();
            const size_t n = names.size();
            v.push_back({ "rvv", names[n - 4].c_str(), { vt, it }, vt, "v", rvvGather() });
            v.push_back({ "rvv", names[n - 3].c_str(), { vt, "int" }, vt, "v", rvvSlide(true) });
            v.push_back({ "rvv", names[n - 2].c_str(), { vt, vt, "int" }, vt, "v", rvvSlide(false) });
            v.push_back({ "rvv", names[n - 1].c_str(), { vt, mt, vt }, vt, "v", compress() });
        }
        (void)sizeof(I);
        return v;
    }();
    return fns;
}

} // namespace

const char* archModuleArch(const std::string& module)
{
    if (module == "neon") return "aarch64";
    if (module == "rvv") return "riscv64";
    return nullptr;
}

void forEachArchFn(const std::string& module, const std::function<void(const std::string& name, const std::string& llvmName,
                                                                       const std::vector<TypeInfo>& params, const TypeInfo& result,
                                                                       const std::string& feature)>& visit)
{
    for (const auto& f : table()) {
        if (module != f.module) continue;
        std::vector<TypeInfo> params;
        for (const char* p : f.params) params.push_back(typeOf(p));
        visit(f.name, std::string("vlang.arch.") + f.module + "." + f.name, params, typeOf(f.result), f.feature);
    }
}

llvm::Function* archWrapper(const std::string& llvmName, CodeGenContext& ctx)
{
    if (llvm::Function* have = ctx.module.getFunction(llvmName)) return have;
    for (const auto& f : table()) {
        if (llvmName != std::string("vlang.arch.") + f.module + "." + f.name) continue;
        std::vector<llvm::Type*> params;
        for (const char* p : f.params) params.push_back(typeInfoToLLVMValueType(typeOf(p), ctx.context));
        auto* fnTy = llvm::FunctionType::get(typeInfoToLLVMValueType(typeOf(f.result), ctx.context), params, false);
        auto* fn = llvm::Function::Create(fnTy, llvm::Function::InternalLinkage, llvmName, ctx.module);
        fn->addFnAttr(llvm::Attribute::AlwaysInline);
        fn->addFnAttr("target-features", llvmTargetFeatures({ f.feature }));
        llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx.context, "entry", fn));
        b.CreateRet(f.body(b, fn, ctx.module));
        return fn;
    }
    return nullptr;
}
