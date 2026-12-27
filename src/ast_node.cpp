#include "ast.h"
#include "debuginfo.h"
#include "codegen_utils.h"
#include "comptime.h"
#include "errorReporter.h"
#include <llvm/IR/Type.h>
#include <llvm/IR/DerivedTypes.h>
#include <functional>

// ===== TypeInfo 构造函数 =====
TypeInfo::TypeInfo()
    : kind(SymbolKind::Invalid), dims(), pointerLevel(0), isFloat(false), className("") {}

TypeInfo::TypeInfo(SymbolKind kind, std::vector<int> dims, int pointerLevel, bool isFloat, std::string className)
    : kind(kind)
    , dims(std::move(dims))
    , pointerLevel(pointerLevel)
    , isFloat(isFloat)
    , className(std::move(className)) {}

// ===== ASTNode =====
void ASTNode::reportError(const std::string& msg) const
{
    reportErrorAt(*this, "代码生成", msg);
}

// ===== 枚举声明节点 =====
EnumDecl::EnumDecl(const std::string& name, TypeInfo underlyingType, std::vector<EnumVariant> variants)
    : name(name), underlyingType(std::move(underlyingType)), variants(std::move(variants)) {}

void EnumDecl::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "EnumDecl(" << name << ")" << std::endl;
    for (const auto& v : variants) {
        std::cout << std::string(indent + 2, ' ') << v.name << " = " << v.value << std::endl;
    }
}

llvm::Value* EnumDecl::codeGen(CodeGenContext& ctx) const
{
    // 枚举值在语义分析阶段已注册为常量，codegen 无需额外操作
    return nullptr;
}

// ===== 外部 C FFI 函数声明节点 =====
ExternFuncDecl::ExternFuncDecl(std::unique_ptr<IdentExpr> name,
                               std::unique_ptr<ParamList> params,
                               TypeInfo returnType)
    : name(std::move(name))
    , params(std::move(params))
    , returnType(std::move(returnType)) {}

void ExternFuncDecl::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "ExternFunc(" << name->ident << ")" << std::endl;
}

llvm::Value* ExternFuncDecl::codeGen(CodeGenContext& ctx) const
{
    const std::string& fnName = linkName.empty() ? name->ident : linkName;
    if (auto* existing = ctx.module.getFunction(fnName)) {
        return existing;
    }

    auto* i8PtrTy = llvm::PointerType::getUnqual(ctx.context);
    std::vector<llvm::Type*> argTypes;
    if (params) {
        for (const auto& p : params->params) {
            if (p->type.kind == SymbolKind::String && p->type.pointerLevel == 0) {
                argTypes.push_back(i8PtrTy);
            } else {
                llvm::Type* ty = typeInfoToLLVMValueType(p->type, ctx.context);
                argTypes.push_back(ty ? ty : llvm::Type::getInt32Ty(ctx.context));
            }
        }
    }

    llvm::Type* retTy = nullptr;
    if (returnType.isVoid) {
        retTy = llvm::Type::getVoidTy(ctx.context);
    } else if (returnType.kind == SymbolKind::String && returnType.pointerLevel == 0) {
        retTy = i8PtrTy;
    } else {
        retTy = typeInfoToLLVMValueType(returnType, ctx.context);
        if (!retTy) retTy = llvm::Type::getInt32Ty(ctx.context);
    }

    llvm::FunctionType* fnTy = llvm::FunctionType::get(retTy, argTypes, isVariadic);
    return llvm::Function::Create(fnTy, llvm::Function::ExternalLinkage, fnName, ctx.module);
}

// ===== 程序节点 =====
Program::Program(std::unique_ptr<IdentExpr> name,
                 std::vector<ImportDecl> imports,
                 std::vector<std::unique_ptr<ClassDecl>> classes,
                 std::vector<std::unique_ptr<EnumDecl>> enums,
                 std::vector<std::unique_ptr<Func>> functions,
                 std::vector<std::unique_ptr<ExternFuncDecl>> externFuncs,
                 std::vector<std::unique_ptr<DeclareStmt>> constDecls)
    : name(std::move(name))
    , imports(std::move(imports))
    , classes(std::move(classes))
    , enums(std::move(enums))
    , externFuncs(std::move(externFuncs))
    , functions(std::move(functions))
    , constDecls(std::move(constDecls)) {}

void Program::print(int indent) const
{
    for (const auto& module : modules) module->print(indent);
    std::cout << std::string(indent, ' ') << "Program(" << (moduleName.empty() ? name->ident : moduleName) << ")" << std::endl;
    for (const auto& e : enums) {
        e->print(indent + 2);
    }
    for (const auto& cls : classes) {
        cls->print(indent + 2);
    }
    for (const auto& func: functions) {
        func->print(indent + 2);
    }
}

void InterfaceMethod::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "InterfaceMethod(" << name << ")" << std::endl;
}

void InterfaceDecl::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Interface(" << name << ")" << std::endl;
    for (const auto& method : methods) method->print(indent + 2);
}

llvm::Value* Program::codeGen(CodeGenContext& ctx) const  
{
    // 声明运行时函数
    ensureStringRuntimeDeclared(ctx);

    // 先建立全部类型与函数声明，使各文件中的类与函数可以互相引用，再生成代码体
    std::vector<const Program*> units;
    for (const auto& module : modules) units.push_back(module.get());
    units.push_back(this);
    auto forEachClass = [&](const std::function<void(const ClassDecl&)>& action) {
        for (auto* unit : units) {
            for (const auto& cls : unit->classes) {
                if (cls->typeParams.empty()) action(*cls); // 泛型模板只生成实例
            }
        }
    };
    for (auto* unit : units) {
        for (const auto& ext : unit->externFuncs) ext->codeGen(ctx);
    }
    forEachClass([&](const ClassDecl& cls) { cls.declareType(ctx); });
    forEachClass([&](const ClassDecl& cls) { cls.declareMembers(ctx); });
    for (auto* unit : units) {
        for (const auto& function : unit->functions) {
            if (function->typeParams.empty()) function->declare(ctx); // 泛型函数只生成实例
        }
    }
    forEachClass([&](const ClassDecl& cls) { cls.codeGen(ctx); });
    for (auto* unit : units) {
        for (const auto& function : unit->functions) {
            if (function->typeParams.empty()) function->codeGen(ctx);
        }
    }

    // C 入口 main(int argc, char** argv)
    auto* i32Ty = llvm::Type::getInt32Ty(ctx.context);
    const bool freestanding = evalComptimeFlag("freestanding");
    llvm::Function* userMain = ctx.module.getFunction("__vlang_user_main");
    llvm::Value* resultVal = llvm::ConstantInt::get(i32Ty, 0);

    if (!freestanding || userMain) {
        auto* i8PtrPtrTy = llvm::PointerType::getUnqual(ctx.context);
        llvm::FunctionType* funcType = llvm::FunctionType::get(i32Ty, {i32Ty, i8PtrPtrTy}, false);
        llvm::Function* mainFunc = llvm::Function::Create(funcType, llvm::Function::ExternalLinkage, "main", ctx.module);

        // 入口基本块
        llvm::BasicBlock* entry = llvm::BasicBlock::Create(ctx.context, "entry", mainFunc);
        ctx.builder.SetInsertPoint(entry);

        if (!freestanding) {
            // 注入命令行参数 (argc, argv)
            auto argIt = mainFunc->arg_begin();
            llvm::Value* argcArg = &*argIt;
            argcArg->setName("argc");
            llvm::Value* argvArg = &*(argIt + 1);
            argvArg->setName("argv");
            ctx.builder.CreateCall(ctx.module.getFunction("vlang_os_init_args"), {argcArg, argvArg});

            // 运行时初始化（分配器、panic 输出、环回收）。引用 __vlang_abi_v1：运行时的 ABI 版本不符时链接失败
            auto* abi = new llvm::GlobalVariable(ctx.module, i32Ty, true, llvm::GlobalValue::ExternalLinkage,
                                                 nullptr, "__vlang_abi_v1");
            ctx.builder.CreateLoad(i32Ty, abi, true, "abi");
            ctx.builder.CreateCall(ctx.module.getFunction("vlang_runtime_init"), {});

            // 线程池初始化
            auto* voidTy = llvm::Type::getVoidTy(ctx.context);
            if (!ctx.module.getFunction("vlang_thread_pool_init"))
                ctx.module.getOrInsertFunction("vlang_thread_pool_init",
                    llvm::FunctionType::get(voidTy, {}, false));
            if (!ctx.module.getFunction("vlang_thread_pool_shutdown"))
                ctx.module.getOrInsertFunction("vlang_thread_pool_shutdown",
                    llvm::FunctionType::get(voidTy, {}, false));
            ctx.builder.CreateCall(ctx.module.getFunction("vlang_thread_pool_init"), {});
        }

        // 调用用户定义的 func main()
        ctx.pushCleanupScope();
        llvm::Value* exitCode = llvm::ConstantInt::get(i32Ty, 0);
        if (userMain) {
            if (userMain->getReturnType()->isVoidTy()) {
                ctx.builder.CreateCall(userMain, {});
            } else {
                llvm::Value* r = ctx.builder.CreateCall(userMain, {}, "user_main_ret");
                exitCode = castValueToType(r, i32Ty, ctx);
            }
        }

        if (!freestanding) {
            // 线程池关闭（等待所有 spawn 完成）
            ctx.builder.CreateCall(ctx.module.getFunction("vlang_thread_pool_shutdown"), {});
        }
        emitScopeCleanup(ctx);

        if (!freestanding) {
            // 运行时关闭（最终的环回收）
            ctx.builder.CreateCall(ctx.module.getFunction("vlang_runtime_shutdown"), {});
        }

        // 返回退出码
        ctx.builder.CreateRet(exitCode);
        resultVal = mainFunc;
    }

    // C ABI：窄整数参数与返回值需要声明扩展方式（RV64 等目标上被调方依赖于此）
    for (auto& function : ctx.module) {
        if (!function.isDeclaration() || function.isIntrinsic()) continue;
        auto extension = [](llvm::Type* type) {
            return type->isIntegerTy(32) ? llvm::Attribute::SExt : llvm::Attribute::ZExt;
        };
        auto isNarrow = [](llvm::Type* type) { return type->isIntegerTy() && type->getIntegerBitWidth() <= 32; };
        if (isNarrow(function.getReturnType())) function.addRetAttr(extension(function.getReturnType()));
        for (auto& arg : function.args()) {
            if (isNarrow(arg.getType())) arg.addAttr(extension(arg.getType()));
        }
    }
    // vlang_vector_len 只是读 VlangVector 的 len 字段（ABI v1 偏移 16）：就地展开，循环条件才能被优化
    if (llvm::Function* vecLen = ctx.module.getFunction("vlang_vector_len")) {
        std::vector<llvm::CallInst*> calls;
        for (llvm::User* user : vecLen->users()) {
            if (auto* call = llvm::dyn_cast<llvm::CallInst>(user); call && call->getCalledFunction() == vecLen) calls.push_back(call);
        }
        for (llvm::CallInst* call : calls) {
            llvm::IRBuilder<> b(call);
            llvm::Value* field = b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), call->getArgOperand(0), 16);
            llvm::Value* len = b.CreateLoad(b.getInt64Ty(), field, "vec.len");
            call->replaceAllUsesWith(len);
            call->eraseFromParent();
        }
    }
    return resultVal;
}

// ===== 语句列表节点 =====
StmtList::StmtList(std::vector<std::unique_ptr<Stmt>> stmts)
    : stmts(std::move(stmts)) {}

void StmtList::print(int indent) const 
{
    std::cout << std::string(indent, ' ') << "StmtList" << std::endl;
    for (const auto& stmt: stmts) {
        stmt->print(indent + 2);
    }
}

llvm::Value* StmtList::codeGen(CodeGenContext& ctx) const
{
    llvm::Value* last = nullptr;
    for (auto& stmt : stmts) {
        debugSetLocation(ctx, *stmt);
        last = stmt->codeGen(ctx);
        flushTemps(ctx);
    }
    return last;
}

// ===== 参数列表节点 =====
ArgList::ArgList(std::vector<std::unique_ptr<Expr>> args)
    : args(std::move(args)) {}

void ArgList::print(int indent) const 
{
    std::cout << std::string(indent, ' ') << "ArgList" << std::endl;
    for (const auto& arg: args) {
        arg->print(indent + 2);
    }
}

llvm::Value* ArgList::codeGen(CodeGenContext& ctx) const 
{
    return nullptr;
}

// ===== 形式参数列表节点 =====
ParamList::ParamList(std::vector<std::unique_ptr<IdentExpr>> params)
    : params(std::move(params)) {}

void ParamList::print(int indent) const 
{
    std::cout << std::string(indent, ' ') << "ParamList" << std::endl;
    for (const auto& param: params) {
        param->print(indent + 2);
    }
}

llvm::Value* ParamList::codeGen(CodeGenContext& ctx) const 
{
    return nullptr;
}
