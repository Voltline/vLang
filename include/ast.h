#pragma once
#include "symbol.h"
#include <memory>
#include <string>
#include <iostream>
#include <unordered_map>
#include <llvm/IR/Function.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>

struct ASTNode;
struct Program;
struct Func;
struct ExternFuncDecl;
struct ClassDecl;
struct FieldDecl;
struct MethodDecl;
struct CtorDecl;
struct MemberAccessExpr;
struct MethodCallExpr;
struct NewExpr;
struct NewArrayExpr;
struct Stmt;
struct StmtList;
struct DeclareStmt;
struct AssignStmt;
struct IfStmt;
struct WhileStmt;
struct ForStmt;
struct SpawnStmt;
struct BreakStmt;
struct ContinueStmt;
struct ReturnStmt;
struct MultiDeclareStmt;
struct MultiAssignStmt;
struct DeferStmt;
struct ForInStmt;
struct Expr;
struct BoolExpr;
struct NumberExpr;
struct FloatNumberExpr;
struct UnaryExpr;
struct BinaryExpr;
struct IdentExpr;
struct FuncCallExpr;
struct ValueCallExpr;
struct SuperCallExpr;
struct LambdaExpr;
struct TupleExpr;
struct TryExpr;
struct StringLiteralExpr;
struct ReadlnExpr;
struct TypenameExpr;
struct FieldCountExpr;
struct MethodCountExpr;
struct FieldNameExpr;
struct MethodNameExpr;
struct InvokeExpr;
struct ArgList;
struct ParamList;
struct TypeInfo;
enum class SymbolKind;
class Scope;

// ===== RAII 清理类型 =====
enum class CleanupKind {
    Ref,         // 释放一个引用（字符串、对象、容器、函数值、weak）
    Value,       // 按值存放的元组：释放其中的引用
    Defer,       // 离开作用域时执行的 defer 语句
};

struct CleanupEntry {
    llvm::Value* addr;       // 变量的 alloca 地址
    CleanupKind kind;
    TypeInfo type;           // 变量的类型（Value 据此释放字段）
    const DeferStmt* deferred = nullptr; // 仅用于 Defer
};

// 一条语句求值过程中产生的、尚无变量接管的拥有型临时值
struct OwnedTemp {
    llvm::AllocaInst* slot;  // 入口块中的槽位；被接管后置空
    CleanupKind kind;
    TypeInfo type;
};

// 循环的跳转目标，以及进入循环时的清理栈深度
struct LoopTarget {
    llvm::BasicBlock* breakBlock;
    llvm::BasicBlock* continueBlock;
    size_t cleanupDepth;
};

// 与当前正在生成的函数绑定的状态；嵌套生成其他函数时由 FunctionScope 整体保存 / 恢复
struct FunctionState {
    // RAII 清理栈：每个作用域一个 CleanupEntry 列表
    std::vector<std::vector<CleanupEntry>> cleanupStack;
    std::vector<LoopTarget> loops;

    // early return 支持：函数级别的返回块和返回值存储
    llvm::BasicBlock* returnBlock = nullptr;
    llvm::AllocaInst* retAlloca = nullptr;
    TypeInfo returnType;

    // 当前语句的临时值，以产生它的 LLVM 值为键
    std::vector<std::pair<llvm::Value*, OwnedTemp>> ownedTemps;

    // for (i, m) in simd<T>.steps(n) 的掩码变量（SymbolInfo*）→ 这一轮的通道数（i32）：
    // 用这个掩码读写时按长度（RVV 的 vl）而不是按掩码
    std::unordered_map<const void*, llvm::Value*> simdStepLen;
    // 正在生成的 async 函数（协程）：帧、挂起时返回的块、不会走到的销毁块
    llvm::Value* coroHandle = nullptr;
    llvm::Value* coroId = nullptr;
    llvm::BasicBlock* coroExit = nullptr;
    llvm::BasicBlock* coroDestroy = nullptr;
    std::unordered_map<const void*, bool> simdStepEvl;
};

struct CodeGenContext: public FunctionState
{
    llvm::LLVMContext& context;
    llvm::Module& module;
    llvm::IRBuilder<>& builder;
    llvm::Function* currentFunction;
    llvm::BasicBlock* currentBlock = nullptr;
    bool lifetimePlacement = false;

    void pushCleanupScope() { cleanupStack.emplace_back(); }
    void popCleanupScope()  { if (!cleanupStack.empty()) cleanupStack.pop_back(); }
    void registerCleanup(llvm::Value* addr, CleanupKind kind, const TypeInfo& type) {
        if (!cleanupStack.empty()) {
            cleanupStack.back().push_back({addr, kind, type});
        }
    }

    // 构造函数简化传参
    CodeGenContext(llvm::LLVMContext& ctx,
                   llvm::Module& mod,
                   llvm::IRBuilder<>& b)
        : context(ctx), module(mod), builder(b) {}
};

extern std::unordered_map<std::string, llvm::StructType*> classStructTypes;
extern std::unordered_map<std::string, std::vector<std::pair<std::string, TypeInfo>>> classFieldLayouts;
extern std::unordered_map<std::string, std::unordered_map<std::string, TypeInfo>> classMethodReturnTypes;
extern std::unordered_map<std::string, std::vector<std::string>> classMethodNames;
// 构造函数与方法的形参类型，键为 LLVM 函数名
extern std::unordered_map<std::string, std::vector<TypeInfo>> memberParamTypes;
// 继承关系：类名 → 父类名；处于继承关系中的类带有虚表指针
extern std::unordered_map<std::string, std::string> classBases;
extern std::unordered_map<std::string, std::vector<std::string>> classChildren;
// 类名 → 方法名 → 实现该方法的 LLVM 函数名（含继承而来的方法）
extern std::unordered_map<std::string, std::unordered_map<std::string, std::string>> classMethodImpls;
extern std::unordered_map<std::string, std::vector<size_t>> classCtorArities;
// 接口：唯一名称 → 方法（按声明顺序，即接口方法表中的下标）
struct InterfaceMethodInfo {
    std::string name;
    std::vector<TypeInfo> params;
    TypeInfo returnType;
};
extern std::unordered_map<std::string, std::vector<InterfaceMethodInfo>> interfaceMethods;
// 类或 struct → 它直接声明实现的接口（继承而来的不在其中）
extern std::unordered_map<std::string, std::vector<std::string>> classInterfaces;

// 正在解析 / 分析的源文件编号，节点创建时记录，供报错定位
extern int currentFileId;
TypeInfo evaluateExprType(const Expr* expr);

// AST节点基类
struct ASTNode
{
    virtual ~ASTNode() = default;

    virtual void print(int indent = 0) const = 0;
    // 必须实现codeGen
    virtual llvm::Value* codeGen(CodeGenContext& ctx) const = 0;

    // 当前节点对应的作用域树节点
    Scope* scope = nullptr;
    int lineno = 0;
    int column = 0;
    int endLine = 0;
    int endColumn = 0;
    int fileId = currentFileId;
    bool isPub = false; // 顶层声明写了 pub：其他模块可以使用

    void reportError(const std::string& msg) const;
};

// 枚举成员定义（无负载或带负载）
struct EnumVariant
{
    std::string name;
    std::unique_ptr<Expr> valueExpr; // 可选显式取值表达式（仅无负载枚举）
    std::vector<std::pair<std::string, TypeInfo>> fields; // 负载字段（带负载枚举）
    int64_t value = 0;               // 语义分析计算后的整数值或 tag 序号
    int lineno = 0;
    int column = 0;
};

// 枚举声明节点
struct EnumDecl: public ASTNode
{
    std::string name;
    TypeInfo underlyingType; // 底层整数类型（默认 i32）
    std::vector<EnumVariant> variants;
    bool hasPayload = false; // 是否包含带负载的变体

    EnumDecl(const std::string& name, TypeInfo underlyingType, std::vector<EnumVariant> variants);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 外部 C FFI 函数声明节点
struct ExternFuncDecl: public ASTNode
{
    std::unique_ptr<IdentExpr> name;
    std::unique_ptr<ParamList> params;
    TypeInfo returnType;
    bool isVariadic = false;
    std::string linkName;

    ExternFuncDecl(std::unique_ptr<IdentExpr> name,
                   std::unique_ptr<ParamList> params,
                   TypeInfo returnType);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// import 声明：内置模块，或由文件加载的模块
struct ImportDecl
{
    std::string path;          // 以 . 分隔的模块路径
    std::string alias;         // import a.b as c; 的 c；为空时用末段名 b
    int lineno = 0;
    int column = 0;
    Program* module = nullptr; // 用户模块；内置模块为空
};

// 程序节点：一个源文件
// 接口中的方法声明：只有签名
struct InterfaceMethod: public ASTNode
{
    std::string name;
    std::unique_ptr<ParamList> params; // Nullable
    TypeInfo returnType;

    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext&) const override { return nullptr; }
};

// interface Shape { func area() -> float; }
struct InterfaceDecl: public ASTNode
{
    std::string name; // 声明阶段之后为全局唯一的名称
    std::vector<std::unique_ptr<InterfaceMethod>> methods;

    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext&) const override { return nullptr; }
};

struct Program: public ASTNode
{
    std::unique_ptr<IdentExpr> name;
    std::string moduleName;    // 被导入模块的唯一名称，主程序为空
    std::vector<std::unique_ptr<Program>> modules; // 主程序持有全部被加载的模块
    std::vector<ImportDecl> imports;
    std::vector<std::unique_ptr<ClassDecl>> classes;
    std::vector<std::unique_ptr<EnumDecl>> enums;
    std::vector<std::unique_ptr<ExternFuncDecl>> externFuncs;
    std::vector<std::unique_ptr<Func>> functions;
    std::vector<std::unique_ptr<DeclareStmt>> constDecls;
    std::vector<std::unique_ptr<InterfaceDecl>> interfaces;

    Program(std::unique_ptr<IdentExpr> name,
            std::vector<ImportDecl> imports,
            std::vector<std::unique_ptr<ClassDecl>> classes,
            std::vector<std::unique_ptr<EnumDecl>> enums,
            std::vector<std::unique_ptr<Func>> functions,
            std::vector<std::unique_ptr<ExternFuncDecl>> externFuncs = {},
            std::vector<std::unique_ptr<DeclareStmt>> constDecls = {});

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 语句节点
struct Stmt: public ASTNode {};

// 类字段声明
struct FieldDecl: public ASTNode
{
    std::unique_ptr<IdentExpr> name;
    TypeInfo type;
    bool isReadonly = false; // 只能在所属类的构造函数里给 this.x 赋值

    FieldDecl(std::unique_ptr<IdentExpr> name, TypeInfo type);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 构造函数声明
struct CtorDecl: public ASTNode
{
    std::unique_ptr<IdentExpr> name;
    std::unique_ptr<ParamList> params;
    std::unique_ptr<StmtList> body;
    Scope* bodyScope = nullptr;
    bool implicitSuper = false; // 未显式调用 super(...)，自动调用父类的无参构造函数

    CtorDecl(std::unique_ptr<IdentExpr> name, std::unique_ptr<ParamList> params, std::unique_ptr<StmtList> body);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 析构函数声明
struct DtorDecl: public ASTNode
{
    std::unique_ptr<IdentExpr> name;
    std::unique_ptr<StmtList> body;
    Scope* bodyScope = nullptr;

    DtorDecl(std::unique_ptr<IdentExpr> name, std::unique_ptr<StmtList> body);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 方法声明
struct MethodDecl: public ASTNode
{
    std::unique_ptr<IdentExpr> name;
    std::unique_ptr<ParamList> params;
    std::unique_ptr<StmtList> body;
    std::unique_ptr<Expr> return_value;
    TypeInfo returnType;
    Scope* bodyScope = nullptr;
    bool isOverride = false;
    bool isOperator = false; // operator + (...)：语义分析时改名为 operator+(参数类型)

    MethodDecl(std::unique_ptr<IdentExpr> name, std::unique_ptr<ParamList> params, std::unique_ptr<StmtList> body, std::unique_ptr<Expr> return_value, TypeInfo returnType = TypeInfo{ SymbolKind::Int, {} });

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 类声明
struct ClassDecl: public ASTNode
{
    std::unique_ptr<IdentExpr> name;
    std::unique_ptr<IdentExpr> baseClass; // Nullable
    std::vector<std::unique_ptr<FieldDecl>> fields;
    std::vector<std::unique_ptr<MethodDecl>> methods;
    bool isStruct = false;
    bool isUnion = false;
    bool isPacked = false;
    uint64_t customAlign = 0;
    std::vector<std::unique_ptr<CtorDecl>> ctors;
    std::unique_ptr<DtorDecl> dtor;
    std::vector<TypeInfo> typeParams;   // 泛型类型参数（同 Func::typeParams）；为空表示普通类型
    std::vector<TypeInfo> baseTypeArgs; // extends Base<T> 中父类的类型实参
    std::vector<std::unique_ptr<IdentExpr>> interfaces; // implements 后列出的接口
    int declEndLine = 0, declEndColumn = 0; // 整个声明的结束位置（泛型实例化时重新解析）

    ClassDecl(std::unique_ptr<IdentExpr> name,
              std::unique_ptr<IdentExpr> baseClass,
              std::vector<std::unique_ptr<FieldDecl>> fields,
              std::vector<std::unique_ptr<MethodDecl>> methods,
              std::vector<std::unique_ptr<CtorDecl>> ctors,
              std::unique_ptr<DtorDecl> dtor = nullptr);

    // 先于所有代码体执行，使类之间可以互相引用
    void declareType(CodeGenContext& ctx) const;
    void declareMembers(CodeGenContext& ctx) const;

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 函数定义节点
struct Func: public Stmt
{
    std::unique_ptr<IdentExpr> name;
    std::unique_ptr<ParamList> params; // Nullable
    std::unique_ptr<StmtList> stmts;
    std::unique_ptr<Expr> return_value;
    TypeInfo returnType;
    Scope* body_scope;
    std::vector<SymbolInfo*> captures; // 闭包捕获列表
    bool isExportC = false;
    std::string sectionName;
    std::string linkName;
    // @target_feature("v", ...)：函数使用的 CPU 扩展（调用处由语义分析检查 cpu.has 保护）
    std::vector<std::string> targetFeatures;
    int featureLine = 0, featureColumn = 0;
    // @dispatch("sve", "neon")：写出的扩展（可以有别的架构的）；语义分析留下当前架构要另编一份的，按先后是优先次序
    bool isAsync = false;   // async func：编成协程，最后两个参数是隐藏的 __actx 与 __atask，返回 void
    TypeInfo asyncResult;   // isAsync 时 return 的类型，也是 await 调用的结果（没有结果时为 void）
    std::vector<std::string> dispatchFeatures;
    std::vector<std::string> dispatchVariants;
    int dispatchLine = 0, dispatchColumn = 0;
    // 泛型函数的类型参数：className 为参数名，typeParams[0]（若有）为约束；为空表示普通函数
    std::vector<TypeInfo> typeParams;
    int declEndLine = 0, declEndColumn = 0; // 整个声明的结束位置（泛型实例化时重新解析）
    // 代码生成的借用分析：函数（连同它调用的函数）是否不会改写任何字段、元素、全局变量或容器，
    // 因而不会释放调用方已有的对象。-1 未知，0 否，1 是，2 正在分析
    mutable int keepsObjects = -1;

    Func(std::unique_ptr<IdentExpr> name, std::unique_ptr<ParamList> params, std::unique_ptr<StmtList> stmts, std::unique_ptr<Expr> return_value, TypeInfo returnType = TypeInfo{ SymbolKind::Int, {} });

    // 创建函数原型；顶层函数在生成任何函数体之前统一声明，从而可以先使用后定义
    llvm::Function* declare(CodeGenContext& ctx) const;
    void emitDispatch(llvm::Function* function, CodeGenContext& ctx) const;

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 语句列表节点
struct StmtList: public ASTNode
{
    std::vector<std::unique_ptr<Stmt>> stmts;

    StmtList(std::vector<std::unique_ptr<Stmt>> stmts);
    
    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override ;
};

// 声明语句节点
struct DeclareStmt: public Stmt
{
    std::unique_ptr<IdentExpr> name;
    std::unique_ptr<Expr> expr; // Nullable

    DeclareStmt(std::unique_ptr<IdentExpr> name, std::unique_ptr<Expr> expr);
    
    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 赋值语句节点
struct AssignStmt: public Stmt
{
    std::unique_ptr<Expr> name;
    std::unique_ptr<Expr> expr;
    std::string compoundOp; // 空或 BinaryExpr 的运算符
    std::unique_ptr<MethodCallExpr> overload; // x[i] = v 调用 operator []=，或 a += b 调用 operator +
    std::unique_ptr<Expr> compoundValue;      // x[i] op= v 且 x 重载了下标：x[i] op v，作为 operator []= 的值

    AssignStmt(std::unique_ptr<Expr> name, std::unique_ptr<Expr> expr, std::string compoundOp = "");

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 条件分支语句节点
struct IfStmt: public Stmt {
    std::unique_ptr<BoolExpr> condition;
    std::unique_ptr<StmtList> if_body;
    std::unique_ptr<StmtList> else_body; // Nullable
    Scope* ifScope;
    Scope* elseScope;

    IfStmt(std::unique_ptr<BoolExpr> condition, std::unique_ptr<StmtList> if_body, std::unique_ptr<StmtList> else_body);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// While循环语句节点
struct WhileStmt: public Stmt
{
    std::unique_ptr<BoolExpr> condition;
    std::unique_ptr<StmtList> loop_body;
    Scope* loopBodyScope;

    WhileStmt(std::unique_ptr<BoolExpr> condition, std::unique_ptr<StmtList> loop_body);
    
    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// For循环语句节点
struct ForStmt: public Stmt
{
    std::unique_ptr<Stmt> init;           // 初始化语句 (declare / assign)
    std::unique_ptr<BoolExpr> condition;  // 循环条件
    std::unique_ptr<Stmt> step;           // 步进语句 (assign)
    std::unique_ptr<StmtList> loop_body;
    Scope* loopBodyScope;

    ForStmt(std::unique_ptr<Stmt> init, std::unique_ptr<BoolExpr> condition,
            std::unique_ptr<Stmt> step, std::unique_ptr<StmtList> loop_body);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 表达式语句（将任意 Expr 包装为 Stmt，用于 invoke 等可以作为独立语句使用的表达式）
struct ExprStmt: public Stmt
{
    std::unique_ptr<Expr> expr;
    explicit ExprStmt(std::unique_ptr<Expr> expr) : expr(std::move(expr)) {}
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// delete 语句（已弃用：RAII 自动管理资源，保留结构体用于兼容）
struct DeleteStmt: public Stmt
{
    std::unique_ptr<Expr> target;

    explicit DeleteStmt(std::unique_ptr<Expr> target);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// break 语句
struct BreakStmt: public Stmt
{
    BreakStmt() = default;
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

struct ContinueStmt: public Stmt
{
    ContinueStmt() = default;
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 早期 return 语句: return expr;
struct ReturnStmt: public Stmt
{
    std::unique_ptr<Expr> value; // Nullable (无表达式则返回默认值)
    std::unique_ptr<Expr> asyncFinish; // async 函数体里：语义分析换成 __atask.__finish(值)
    explicit ReturnStmt(std::unique_ptr<Expr> value = nullptr);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 多变量声明: let a, b = f(); / let val, ok = ch.recv();
// 名称 _ 表示丢弃；同一作用域内已有的同类型变量直接赋值（至少要有一个新变量）
struct MultiDeclareStmt: public Stmt
{
    std::vector<std::string> names;
    std::unique_ptr<Expr> expr;
    std::vector<bool> isNew;       // 语义分析：该名称是否为新变量
    TypeInfo channelTypeInfo;      // 右侧为 ch.recv() 时的 channel 类型

    MultiDeclareStmt(std::vector<std::string> names, std::unique_ptr<Expr> expr);

    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 多变量赋值: a, b = f(); / a, b = b, a;
struct MultiAssignStmt: public Stmt
{
    std::vector<std::unique_ptr<Expr>> targets; // 空指针表示丢弃（_）
    std::unique_ptr<Expr> expr;

    MultiAssignStmt(std::vector<std::unique_ptr<Expr>> targets, std::unique_ptr<Expr> expr);

    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// defer 语句：离开当前花括号时逆序执行
struct DeferStmt: public Stmt
{
    std::unique_ptr<StmtList> body;

    explicit DeferStmt(std::unique_ptr<StmtList> body);

    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override; // 登记到当前清理作用域
    void run(CodeGenContext& ctx) const;                      // 在作用域出口生成语句体
};

// range-for channel 语句: for val in ch { ... }
struct ForInStmt: public Stmt
{
    std::string valName;              // 循环变量名
    std::string maskName;             // for (i, m) in simd<T>.steps(n) 的掩码名，其余为空
    bool evl = false;                 // steps 循环按 RVV 的 vl 读写（可伸缩，函数标了 "v"）
    std::unique_ptr<Expr> iterable;   // 容器、字符串或 channel
    std::unique_ptr<StmtList> body;   // 循环体
    TypeInfo iterableType;
    TypeInfo elemType;
    Scope* loopBodyScope = nullptr;

    ForInStmt(const std::string& valName,
                        std::unique_ptr<Expr> iterable,
                        std::unique_ptr<StmtList> body);

    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// unsafe 块语句: unsafe { ... }
struct UnsafeStmt: public Stmt
{
    std::unique_ptr<StmtList> body;
    Scope* bodyScope = nullptr;

    explicit UnsafeStmt(std::unique_ptr<StmtList> body);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 内联汇编语句: asm("template", "constraints", args...)
struct AsmStmt: public Stmt
{
    std::string asmTemplate;
    std::string constraints;
    std::vector<std::unique_ptr<Expr>> args;

    AsmStmt(std::string asmTemplate, std::string constraints, std::vector<std::unique_ptr<Expr>> args);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// match 语句的模式与分支
struct MatchPattern
{
    bool isVariantBinding = false; // Circle(r) / Rect(w, h)
    std::string variantName;
    std::vector<std::string> bindings;
    std::unique_ptr<Expr> expr;    // 单元变体名、整数或字符串字面量
    int64_t resolvedTag = -1;      // 语义分析解析出的枚举 tag/值
    int lineno = 0;
    int column = 0;
};

struct MatchArm
{
    bool isDefault = false;
    std::vector<MatchPattern> patterns;
    std::unique_ptr<StmtList> body;
    Scope* bodyScope = nullptr;
    int lineno = 0;
    int column = 0;
};

struct MatchStmt: public Stmt
{
    std::unique_ptr<Expr> subject;
    TypeInfo subjectType;
    std::vector<MatchArm> arms;

    MatchStmt(std::unique_ptr<Expr> subject, std::vector<MatchArm> arms);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// select case 类型
enum class SelectCaseKind {
    Recv,    // case val = ch.recv(): { ... }
    Send,    // case ch.send(expr): { ... }
    Default, // default: { ... }
};

// select 分支
struct SelectCase {
    SelectCaseKind kind;
    std::unique_ptr<Expr> channel;    // channel 表达式 (Recv/Send)
    std::string recvVarName;          // recv 时的变量名
    std::unique_ptr<Expr> sendValue;  // send 时的值表达式
    std::unique_ptr<StmtList> body;   // 分支体
    TypeInfo channelTypeInfo;         // channel 的类型信息
    Scope* bodyScope = nullptr;
};

// select 语句: select { case val = ch.recv(): { ... } case ch.send(x): { ... } default: { ... } }
struct SelectStmt: public Stmt
{
    std::vector<std::unique_ptr<SelectCase>> cases;

    explicit SelectStmt(std::vector<std::unique_ptr<SelectCase>> cases);

    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// spawn 语句（goroutine-like 并发块）
struct SpawnStmt: public Stmt
{
    std::unique_ptr<StmtList> body;
    Scope* bodyScope = nullptr;
    std::vector<SymbolInfo*> captures; // 按值捕获的外层变量

    explicit SpawnStmt(std::unique_ptr<StmtList> body);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 表达式节点
struct Expr: public ASTNode {};

// job { ... }：只执行一次的任务对象；捕获与 spawn 相同（按值、必须可共享）
struct JobExpr: public Expr
{
    std::unique_ptr<StmtList> body;
    Scope* bodyScope = nullptr;
    std::vector<SymbolInfo*> captures;

    explicit JobExpr(std::unique_ptr<StmtList> body);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// Bool表达式节点，类型为 bool
struct BoolExpr: public Expr
{
    std::string symbol;  // 比较: "==","!=","<","<=",">",">="  逻辑: "&&","||","!"
    // 比较运算时使用
    std::unique_ptr<Expr> lhs;
    std::unique_ptr<Expr> rhs;
    // 逻辑运算时使用（&&, ||, !）
    std::unique_ptr<BoolExpr> bool_lhs;
    std::unique_ptr<BoolExpr> bool_rhs;

    // 比较运算构造函数
    BoolExpr(std::string symbol, std::unique_ptr<Expr> lhs, std::unique_ptr<Expr> rhs);
    // 逻辑二元运算构造函数 (&&, ||)
    BoolExpr(std::string symbol, std::unique_ptr<BoolExpr> bool_lhs, std::unique_ptr<BoolExpr> bool_rhs);
    // 逻辑一元运算构造函数 (!)
    BoolExpr(std::string symbol, std::unique_ptr<BoolExpr> operand);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 整数常量节点
struct NumberExpr: public Expr
{
    int64_t value;
    int intBits; // 1 = bool，8 = byte（字符字面量），0 = 由大小决定 int 或 i64
    explicit NumberExpr(int64_t val, int intBits = 0);
    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

struct FloatNumberExpr: public Expr
{
    double value;
    explicit FloatNumberExpr(double val);
    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

struct NilExpr: public Expr
{
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 一元运算符节点
// 指向另一个表达式而不拥有它：运算符重载改写成方法调用时，接收者和实参仍归原来的节点所有
struct ExprRef: public Expr
{
    const Expr* target;
    explicit ExprRef(const Expr* target);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

struct UnaryExpr: public Expr
{
    char op;
    std::unique_ptr<Expr> rhs;
    std::unique_ptr<MethodCallExpr> overload; // -x 调用了 operator -()
    UnaryExpr(char op, std::unique_ptr<Expr> rhs);
    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 取地址表达式节点
struct AddressOfExpr: public Expr
{
    std::unique_ptr<Expr> target;
    AddressOfExpr(std::unique_ptr<Expr> target);
    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 解引用表达式节点
struct DereferenceExpr: public Expr
{
    std::unique_ptr<Expr> pointerExpr;
    DereferenceExpr(std::unique_ptr<Expr> pointerExpr);
    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
    llvm::Value* getPointerValue(CodeGenContext& ctx) const;
};

// 二元运算符节点
struct BinaryExpr: public Expr 
{
    char op; // + - * / % & | ^，'l' 为 <<，'r' 为 >>
    std::unique_ptr<Expr> lhs, rhs;
    std::unique_ptr<MethodCallExpr> overload; // 左侧类型重载了这个运算符
    BinaryExpr(char op, std::unique_ptr<Expr> lhs, std::unique_ptr<Expr> rhs);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 数组下标访问运算节点
struct ArraySubscriptExpr: public Expr
{
    std::unique_ptr<Expr> array;
    std::vector<std::unique_ptr<Expr>> subscript;
    std::unique_ptr<MethodCallExpr> overload; // 读取 x[i] 调用了 operator []
    ArraySubscriptExpr(std::unique_ptr<Expr> array, std::vector<std::unique_ptr<Expr>> subscript);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
    llvm::Value* getAddress(CodeGenContext& ctx) const;
};

// 成员访问表达式
struct MemberAccessExpr: public Expr
{
    std::unique_ptr<Expr> target;
    std::unique_ptr<IdentExpr> member;
    SymbolInfo* symbol = nullptr; // target 为模块名时，指向模块中的函数或枚举值

    MemberAccessExpr(std::unique_ptr<Expr> target, std::unique_ptr<IdentExpr> member);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
    llvm::Value* getPointer(CodeGenContext& ctx, llvm::Value** owner = nullptr) const;
};

// 方法调用表达式
struct MethodCallExpr: public Expr
{
    std::unique_ptr<Expr> target;
    std::unique_ptr<IdentExpr> method;
    std::unique_ptr<ArgList> args; // Nullable
    SymbolInfo* function = nullptr; // target 为模块名时，指向被调用的函数
    std::vector<TypeInfo> typeArgs; // 显式给出的类型实参：utils.max<i64>(a, b)
    std::unique_ptr<Expr> fieldCallee; // 调用存放在字段中的函数值时，指向该字段（此时 target 为空）

    MethodCallExpr(std::unique_ptr<Expr> target, std::unique_ptr<IdentExpr> method, std::unique_ptr<ArgList> args);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 结构体/联合体/枚举变体具名构造表达式: Vec3(x: 1.0, y: 2.0), mod.Vec3(x: 1.0), Shape.Circle(radius: 1.0)
struct StructInitExpr: public Expr
{
    std::unique_ptr<Expr> target; // 可为空（如 Vec3(...)），非空时为模块或枚举名（如 mod.Vec3(...) / Shape.Circle(...)）
    std::string name;
    std::vector<std::pair<std::string, std::unique_ptr<Expr>>> fields;
    TypeInfo resolvedType;
    std::vector<TypeInfo> typeArgs; // Pair<int, string>(first: 1, second: "a")
    int64_t resolvedVariantTag = -1; // >= 0 时表示带负载枚举变体构造
    std::unique_ptr<Expr> asCall;    // 名字是函数或方法时，这是全部实参都具名的调用 f(x: 1)

    StructInitExpr(std::unique_ptr<Expr> target, std::string name,
                   std::vector<std::pair<std::string, std::unique_ptr<Expr>>> fields);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 编译期布局查询表达式: sizeof(T), alignof(T), offsetof(T, field)
struct LayoutQueryExpr: public Expr
{
    enum class Kind { SizeOf, AlignOf, OffsetOf };
    Kind kind;
    TypeInfo queryType;
    std::string fieldName;
    uint64_t resolvedValue = 0;

    LayoutQueryExpr(Kind kind, TypeInfo queryType, std::string fieldName = "");

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 显式标量类型转换表达式: u64(x), f64(x), i8(x), ...
struct CastExpr: public Expr
{
    TypeInfo targetType;
    std::unique_ptr<Expr> value;

    CastExpr(TypeInfo targetType, std::unique_ptr<Expr> value);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// new 表达式
struct NewExpr: public Expr
{
    std::unique_ptr<IdentExpr> className;
    std::unique_ptr<ArgList> args; // Nullable
    std::vector<TypeInfo> typeArgs; // new Stack<int>()

    NewExpr(std::unique_ptr<IdentExpr> className, std::unique_ptr<ArgList> args);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// new T[n] 数组堆分配表达式
struct NewArrayExpr: public Expr
{
    std::string elementTypeName; // "int" 或 "float"
    bool isFloat;
    std::unique_ptr<Expr> sizeExpr;

    NewArrayExpr(const std::string& elementTypeName, bool isFloat, std::unique_ptr<Expr> sizeExpr);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 标识符节点
struct IdentExpr: public Expr
{
    std::string ident;
    TypeInfo type;
    SymbolInfo* symbol = nullptr; // 语义分析时绑定的符号（按出现位置解析，不受后续同名声明影响）
    bool lastUse = false;         // 局部变量在这里最后一次使用：交出所有权时可以直接移走，不做计数增减
    IdentExpr(const std::string& ident, TypeInfo type = TypeInfo());

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;

    friend std::ostream& operator<<(std::ostream& os, const IdentExpr& ident) {
        os << ident.ident;
        return os;
    }
};

// 函数调用表达式节点
struct FuncCallExpr: public Expr
{
    std::unique_ptr<IdentExpr> name;
    std::unique_ptr<ArgList> args; // Nullable
    std::vector<TypeInfo> typeArgs; // 显式给出的类型实参：max<i64>(a, b)
    bool addrOf = false;            // 内置的 addr_of(x)：取值类型左值的地址，得到 rawptr<T>

    FuncCallExpr(std::unique_ptr<IdentExpr> name, std::unique_ptr<ArgList> args);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 调用函数值: handlers[i](x)、f(1)(2)
struct ValueCallExpr: public Expr
{
    std::unique_ptr<Expr> callee;
    std::unique_ptr<ArgList> args; // Nullable

    ValueCallExpr(std::unique_ptr<Expr> callee, std::unique_ptr<ArgList> args);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// super(...) 调用父类构造函数；super.method(...) 调用父类的方法实现
struct SuperCallExpr: public Expr
{
    std::string method;            // 空表示构造函数
    std::unique_ptr<ArgList> args; // Nullable
    std::unique_ptr<IdentExpr> self;
    std::string baseClass;         // 语义分析填写
    TypeInfo returnType;

    SuperCallExpr(std::string method, std::unique_ptr<ArgList> args);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 匿名函数，按值捕获外层变量
struct LambdaExpr: public Expr
{
    std::unique_ptr<ParamList> params; // Nullable
    std::unique_ptr<StmtList> body;
    TypeInfo returnType;
    Scope* bodyScope = nullptr;
    std::vector<SymbolInfo*> captures;

    bool sendable = false;  // spawn -> T { ... } 的函数体：捕获按 spawn 的规则检查
    bool isAsync = false;   // async -> T { ... } 的函数体：编成协程，参数是 (__actx, __atask)
    TypeInfo asyncResult;   // isAsync 时 return 的类型（没有结果时为 void）
    LambdaExpr(std::unique_ptr<ParamList> params, std::unique_ptr<StmtList> body, TypeInfo returnType);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// await t、await f(x)：在 async 函数里等一个 task，没做完时挂起（不占线程）
struct AwaitExpr: public Expr
{
    std::unique_ptr<Expr> operand;      // task<T>，或者一个 async 函数的调用
    // 语义分析填写：保存 task 的隐藏局部变量、它的初值、登记恢复点与取结果的调用
    std::string taskVar;
    std::unique_ptr<Expr> taskInit;     // operand 本身（task），或 __task_new<T>()（调用 async 函数时）
    std::unique_ptr<Expr> start;        // 调用 async 函数：f(x, __actx, __awaitN)；等现成的 task 时为空
    std::unique_ptr<Expr> registerCall; // __awaitN.__await(__actx, 帧)
    std::unique_ptr<Expr> waitCall;     // __awaitN.wait()
    TypeInfo type;                      // 结果类型（void 时没有值）
    Scope* scopeAt = nullptr;

    explicit AwaitExpr(std::unique_ptr<Expr> operand);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 协程的帧地址（i64）：await 登记恢复点时用，只由语义分析生成
struct CoroFrameExpr: public Expr
{
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 逗号分隔的多个值: return a, b; / x, y = y, x;
struct TupleExpr: public Expr
{
    std::vector<std::unique_ptr<Expr>> elements;
    TypeInfo type;         // 语义分析填写：return 语句为函数返回类型
    bool isReturn = false;

    explicit TupleExpr(std::vector<std::unique_ptr<Expr>> elements);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// try f(): 末位的 error 非 nil 时从当前函数返回它，否则得到其余的值
struct TryExpr: public Expr
{
    std::unique_ptr<Expr> call;
    TypeInfo callType; // 语义分析填写
    TypeInfo type;     // 去掉 error 之后的类型

    explicit TryExpr(std::unique_ptr<Expr> call);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 参数列表节点
struct ArgList: public ASTNode
{
    std::vector<std::unique_ptr<Expr>> args;
    // 具名实参 f(a, size: 2)：与 args 一一对应，位置实参为空串；没有具名实参时为空
    std::vector<std::string> names;
    bool trailing = false; // 最后一个实参是写在括号后的尾随闭包 f(a) func() { ... }

    ArgList(std::vector<std::unique_ptr<Expr>> args);

    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 形式参数列表节点
struct ParamList: public ASTNode
{
    std::vector<std::unique_ptr<IdentExpr>> params;
    // 默认值 size: int = 8：与 params 一一对应，没有默认值的为空；一个都没有时整个为空
    std::vector<std::unique_ptr<Expr>> defaults;

    ParamList(std::vector<std::unique_ptr<IdentExpr>> params);
    
    void print(int indent = 0) const override;

    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

extern Program* rootProgram; // 最近一次解析得到的程序

// 字符串字面量节点
struct StringLiteralExpr: public Expr
{
    std::string value;
    explicit StringLiteralExpr(const std::string& val);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// f 字符串中 {} 的格式说明：[<|>][0][宽度][.精度][类型]
struct FormatSpec
{
    int align = 0;      // '<' 或 '>'；0 为默认（数值右对齐，其余左对齐）
    bool zero = false;
    int width = 0;
    int precision = -1;
    char type = 0;      // d x X o b c f e s
};

// f 字符串
struct FormatExpr: public Expr
{
    struct Part {
        std::string text;            // value 为空时的字面内容
        std::unique_ptr<Expr> value;
        std::string specText;
        FormatSpec spec;
    };
    std::vector<Part> parts;
    void addText(const std::string& text);
    void addValue(std::unique_ptr<Expr> value, const std::string& specText);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// print / println / eprint / eprintln
struct PrintExpr: public Expr
{
    std::vector<std::unique_ptr<Expr>> values;
    bool newline;
    bool toStderr;
    PrintExpr(std::vector<std::unique_ptr<Expr>> values, bool newline, bool toStderr);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 列表字面量 [a, b, c]，得到 vector
struct ListExpr: public Expr
{
    std::vector<std::unique_ptr<Expr>> elements;
    TypeInfo type; // 由语义分析确定
    explicit ListExpr(std::vector<std::unique_ptr<Expr>> elements);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// C++ 风格容器构造：vector<T>(n, val), deque<T>(n, val), map<K,V>(), queue<T>(), channel<T>(cap)
struct ContainerInitExpr: public Expr
{
    TypeInfo type;
    std::unique_ptr<ArgList> args;
    ContainerInitExpr(TypeInfo type, std::unique_ptr<ArgList> args);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// simd<T, N>(...) 逐通道构造，或 simd<T, N>.splat(x) / .load(s, i) / .from(v)
struct SimdExpr: public Expr
{
    TypeInfo type;
    std::string op;     // "" 为逐通道构造
    std::unique_ptr<ArgList> args;
    SimdExpr(TypeInfo type, std::string op, std::unique_ptr<ArgList> args);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// readln 内建函数节点（从 stdin 读取一行，返回字符串）
struct ReadlnExpr: public Expr
{
    ReadlnExpr() = default;
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// ===== 反射内建函数节点 =====

// typename(expr) -> 返回类名字符串
struct TypenameExpr: public Expr
{
    std::unique_ptr<Expr> target;
    explicit TypenameExpr(std::unique_ptr<Expr> target);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// fieldcount(expr) -> 返回字段数量
struct FieldCountExpr: public Expr
{
    std::unique_ptr<Expr> target;
    explicit FieldCountExpr(std::unique_ptr<Expr> target);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// methodcount(expr) -> 返回方法数量
struct MethodCountExpr: public Expr
{
    std::unique_ptr<Expr> target;
    explicit MethodCountExpr(std::unique_ptr<Expr> target);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// fieldname(expr, index) -> 返回第 index 个字段的名称
struct FieldNameExpr: public Expr
{
    std::unique_ptr<Expr> target;
    std::unique_ptr<Expr> index;
    FieldNameExpr(std::unique_ptr<Expr> target, std::unique_ptr<Expr> index);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// methodname(expr, index) -> 返回第 index 个方法的名称
struct MethodNameExpr: public Expr
{
    std::unique_ptr<Expr> target;
    std::unique_ptr<Expr> index;
    MethodNameExpr(std::unique_ptr<Expr> target, std::unique_ptr<Expr> index);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// invoke(obj, name_expr [, args...]) -> 运行时按名称调用方法
struct InvokeExpr: public Expr
{
    std::unique_ptr<Expr> target;
    std::unique_ptr<Expr> methodName;
    std::unique_ptr<ArgList> args;  // nullable
    InvokeExpr(std::unique_ptr<Expr> target, std::unique_ptr<Expr> methodName, std::unique_ptr<ArgList> args);
    void print(int indent = 0) const override;
    llvm::Value* codeGen(CodeGenContext& ctx) const override;
};

// 获取或创建 vLang 字符串结构体类型 %__vlang_string = type { i32, i8* }
