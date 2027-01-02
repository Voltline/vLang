#pragma once
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>
struct ASTNode;
struct TypeInfo;
// 工具（LSP）用：非空时语义分析把解析过的名字（IdentExpr、MemberAccessExpr、MethodCallExpr）依次记在这里
extern std::vector<const ASTNode*>* gToolRefs;
// 内置类型（vector、map、string……）的方法名
std::vector<std::string> builtinMethodNames(const TypeInfo& type);
#include <vector>
#include <unordered_map>
#include "symbol.h"
#include "ast.h"

// 工具（LSP 补全）用：光标处放一个占位名字，语义分析走到它时记下那里的作用域或 "目标." 的目标
//   __lsp_hole          标识符补全：记下所在作用域
//   目标.__lsp_member    成员补全：记下目标表达式（模块名时记下模块名）
struct LspProbe {
    bool hit = false;
    Scope* scope = nullptr;
    const Expr* target = nullptr;
    std::string module;
};
extern LspProbe* gLspProbe;

// 由 main.cpp 提供：重新解析一段源码，用于泛型实例化
std::unique_ptr<Program> parseSnippet(int fileId, const std::string& text);

class SemanticAnalyzer
{
public:
    void analyze(Program& program);
    std::unique_ptr<Scope> rootScope = nullptr;
private:
    // 会产生独立执行环境的代码块：嵌套函数（按引用捕获）、spawn 块与匿名函数（按值捕获）
    struct CaptureFrame {
        Scope* scope;
        std::vector<SymbolInfo*>* captures;
        bool shared; // 捕获的变量可能在其他代码执行期间被改写：按引用捕获，或存放在匿名函数对象中
    };
    // 一次函数调用及其所在的捕获帧：调用方需要能提供被调函数捕获的变量
    struct CallSite {
        std::vector<CaptureFrame> frames;
        const Func* callee;
    };
    // 具名函数作为值使用：捕获分析结束后才能确定它是否依赖外层变量
    struct FunctionUse {
        const ASTNode* node;
        const Func* function;
    };
    enum class ReturnKind { None, Plain, Value, Defer }; // 不可 return / 仅 return; / 可带返回值 / defer 语句体

    Scope* currentScope = nullptr;
    int loopDepth = 0; // 循环嵌套深度（用于 break 校验）
    int unsafeDepth = 0; // unsafe 块嵌套深度
    // @target_feature：当前函数编译时打开的 CPU 扩展（闭包、spawn 的函数体为空）
    std::vector<std::string> funcFeatures;
    bool simdStepsHere = false; // 正在分析 for (i, m) in 的 iterable：允许 simd<T>.steps(n)
    // if (cpu.has("v")) { ... } 里可以调用需要这些扩展的函数
    std::vector<std::set<std::string>> guardFeatures;
    std::set<std::string> availableFeatures() const;
    bool scalableAllowed() const;
    void checkTargetFeatures(Func& func);
    void checkDispatch(Func& func, bool topLevel);
    void checkFeatureCall(const ASTNode& node, const Func& callee, const std::string& name);
    std::set<std::string> guardedFeatures(const BoolExpr& condition) const;
    void analyzeCpuHas(MethodCallExpr& call);
    void analyzeJob(JobExpr& job);
    ReturnKind returnKind = ReturnKind::None;
    TypeInfo returnType; // 当前函数的返回类型，仅 ReturnKind::Value 时有意义
    std::vector<CaptureFrame> captureFrames;
    // std.parallel_for / parallel_chunks / parallel_reduce 的函数体：会在多个线程上同时执行。
    // uses 记录用到的外部变量：(用到的次数, 其中 v[i] 读与 v.len() 的次数)
    struct ParallelFrame {
        Scope* scope;
        const ASTNode* node;
        std::map<SymbolInfo*, std::pair<int, int>> uses;
    };
    std::vector<ParallelFrame> parallelFrames;
    const LambdaExpr* parallelLambda = nullptr; // 下一个要分析的并行函数体
    bool parallelPending = false;
    bool outsideParallel(Scope* declScope) const;
    void parallelRead(const Expr* target);
    void finishParallel(const ParallelFrame& frame);
    std::vector<CallSite> callSites;
    std::vector<FunctionUse> functionUses;
    std::unordered_map<SymbolInfo*, Scope*> capturedFrom; // 被捕获符号的声明作用域
    // 局部变量的最后一次使用：记下声明和每次引用所在的循环层数、函数层数和外层语句，
    // 全部分析完（捕获与取地址都已确定）后，标出可以直接移走的那一次引用
    struct VarDecl { int loopDepth; size_t frameDepth; };
    struct VarUse { IdentExpr* ident; int loopDepth; size_t frameDepth; std::vector<int> openStmts; };
    std::unordered_map<SymbolInfo*, VarDecl> localDecls;
    std::unordered_map<SymbolInfo*, std::vector<VarUse>> localUses;
    std::vector<int> openStmts; // 正在分析的语句（由外到内）的编号
    int stmtCounter = 0;
    int useLoopDepth = 0;       // 循环层数：和 loopDepth 不同，条件、步进也算在循环里，函数体不清零
    void recordLocalDecl(const std::string& name);
    void markLastUses();
    std::unordered_map<std::string, ClassDecl*> classDecls; // 已注册的类声明
    std::unordered_map<std::string, InterfaceDecl*> interfaceDecls; // 接口唯一名称 → 声明
    // 类型参数的约束：T: Shape 要求类型实参实现接口 Shape
    struct ConstraintCheck {
        const ASTNode* node;
        std::string name;
        std::vector<TypeInfo> params;
        std::vector<TypeInfo> args;
        Scope* scope;
    };
    std::vector<ConstraintCheck> deferredConstraints; // 类型登记完成之前实例化的泛型类型
    bool checkConstraints(const ConstraintCheck& check);
    void analyzeAddrOf(FuncCallExpr& call);
    // 运算符重载：声明的检查与改名，以及把运算改写成方法调用
    void checkOperatorDecl(MethodDecl& method);
    std::string findOperator(const ASTNode& node, const TypeInfo& self, const std::string& symbol,
                             const std::vector<const Expr*>& args, bool report);
    std::unique_ptr<MethodCallExpr> makeOperatorCall(const ASTNode& node, const Expr* self, const std::string& method,
                                                     const std::vector<const Expr*>& args);
    bool hasOperators(const TypeInfo& type, const std::string& symbol);
    bool isUserValueOrObject(const TypeInfo& type);
    bool rejectTupleOperand(const Expr& operand, const TypeInfo& type);
    void checkReturnedSpans(const ReturnStmt& stmt);
    bool analyzeOperatorAssign(AssignStmt& assign);
    void checkSpanBulk(MethodCallExpr& call, const TypeInfo& span, const std::string& name, size_t argCount);
    std::unordered_map<std::string, SymbolInfo*> classSymbols; // 类的唯一名称 → 符号
    std::unordered_map<std::string, EnumDecl*> enumDecls; // 已注册的枚举声明
    std::unordered_map<std::string, SymbolInfo*> enumSymbols; // 枚举唯一名称 → 类型符号
    std::unordered_map<std::string, std::unordered_map<std::string, SymbolInfo>> enumVariantSymbols; // 枚举唯一名称 → 成员符号
    std::map<Scope*, std::unordered_map<std::string, std::string>> bareEnumHints; // 旧裸枚举名 → 限定名 Fix-It 提示
    Scope* moduleScope = nullptr;  // 正在分析的源文件的顶层作用域
    std::map<Scope*, std::set<std::string>> moduleAliases; // 各文件导入的模块名
    // 各文件经由导入可以看到、但对方没有写 pub 的名字（"模块.名字"）；过渡期使用时给出警告
    std::map<Scope*, std::set<std::string>> privateAliases;
    std::set<std::pair<Scope*, std::string>> warnedPrivate;
    void checkPub(const ASTNode& node, const std::string& qualified);
    ClassDecl* currentClass = nullptr;
    bool inCtor = false; // 正在分析 currentClass 的构造函数
    // 字段 name 在类 className（含父类）中的声明；owner 为声明它的类
    const FieldDecl* findFieldDecl(const std::string& className, const std::string& name, std::string* owner = nullptr);
    void checkReadonlyField(Expr& target);
    void analyzeSyncMethod(MethodCallExpr& call, const TypeInfo& type);
    void analyzeSimdExpr(SimdExpr& expr);
    void analyzeSimdMethod(MethodCallExpr& call, const TypeInfo& type);
    void checkScalarCondition(const BoolExpr& condition);
    bool isShareable(const TypeInfo& type, std::string& why);
    bool isShareableClass(const std::string& className, std::string& why);
    bool containsMutableContainer(const TypeInfo& type, std::string& found);
    std::unordered_map<std::string, std::pair<bool, std::string>> shareableClasses; // 类名 → (可共享, 原因)
    // ===== 泛型 =====
    // 一个泛型函数的实例：重新解析模板的源码得到，在带类型别名的作用域中分析
    struct FuncInstance {
        std::unique_ptr<Func> func;
        Program* module;
        Scope* scope;
        int callFile, callLine, callColumn; // 第一次实例化它的调用位置
    };
    std::unordered_map<const Func*, Program*> genericModules; // 泛型函数 → 所属源文件
    std::map<std::string, SymbolInfo*> funcInstances;         // 模板与类型实参 → 实例的符号
    std::vector<FuncInstance> pendingInstances;              // 待分析函数体的实例
    static bool isGenericFunc(const SymbolInfo* symbol);
    SymbolInfo* analyzeGenericCall(const ASTNode& call, const std::string& name, SymbolInfo& generic,
                                   ArgList* args, std::vector<TypeInfo>& explicitArgs);
    SymbolInfo* instantiateFunc(const ASTNode& node, SymbolInfo& generic, const std::vector<TypeInfo>& typeArgs);
    Scope* createInstanceScope(Scope* moduleScope, const std::vector<TypeInfo>& params, const std::vector<TypeInfo>& args);
    void analyzeInstances();
    // 泛型 class/struct 的实例
    struct ClassInstance {
        std::unique_ptr<ClassDecl> cls;
        Program* module;
        int callFile, callLine, callColumn;
        bool analyzed = false;
    };
    std::unordered_map<const ClassDecl*, Program*> genericClassModules;
    std::map<std::string, std::string> classInstanceNames; // 模板与类型实参 → 实例的唯一名称
    std::map<std::string, std::pair<const ClassDecl*, std::vector<TypeInfo>>> classInstanceArgs; // 实例 → 模板与类型实参
    void unifyType(const TypeInfo& pattern, const TypeInfo& actual, const std::set<std::string>& params,
                   std::map<std::string, TypeInfo>& bound);
    std::vector<ClassInstance> classInstances;
    std::set<std::string> registeredClassNames;
    bool classesRegistered = false; // registerClasses 已完成：新实例立即登记
    std::string instantiateClass(const ASTNode& node, const ClassDecl& tmpl, const std::vector<TypeInfo>& typeArgs);
    void registerClassOnce(ClassDecl& cls);
    // 解析 extends 后的父类（可以是泛型实例），返回唯一名称，失败时为空
    std::string resolveBaseClass(ClassDecl& cls);
    const Expr* leadingSuper = nullptr; // 当前构造函数开头的 super(...)
    Scope* classScope = nullptr; // 当前类的字段作用域

    // ===== 声明阶段：对全部源文件依次执行，之后才分析代码体 =====
    void registerBuiltins();
    void importBuiltinModule(const std::string& name, const std::string& alias);
    // arch.neon / arch.rvv 的函数（LLVM 名字）→ 需要的 CPU 扩展与所属架构
    std::map<std::string, std::pair<std::string, std::string>> archFnNeeds;
    void declareModule(Program& module);
    void linkImports(Program& module);
    void registerClasses(const std::vector<Program*>& modules);
    void registerClass(ClassDecl& cls);
    void resolveSignatures(Program& module);
    void checkClassLayouts(const std::vector<ClassDecl*>& classes);
    // 切换到某个源文件的顶层作用域
    void enterModule(Program& module);

    // 把类型中的类名解析为全局唯一的名称；allowTuple：允许多返回值
    void resolveType(const ASTNode& node, TypeInfo& type, bool allowTuple = false);
    SymbolInfo* resolveClass(const std::string& name);
    void resolveParams(const ParamList* params);
    // 默认值：检查后折叠成字面量；forbidden 非空时这里不允许默认值（构造函数、接口方法、外部函数、匿名函数）
    void resolveDefaults(const ParamList* params, const char* forbidden = nullptr);
    // 具名实参、默认值与尾随闭包改写成按形参顺序的完整实参表；失败时已报错并返回 false
    bool normalizeCall(const ASTNode& node, std::unique_ptr<ArgList>& args, const ParamList* params, const std::string& name);
    // 全部实参具名的 f(x: 1) 指的是函数或方法而不是 struct 构造
    bool isNamedCall(StructInitExpr& init);

    void analyzeModule(Program& module);
    void analyzeClass(ClassDecl& cls);
    void analyzeMember(ASTNode& member, Scope*& bodyScope, ParamList* params, StmtList* body,
                       Expr* returnValue, ReturnKind kind, const TypeInfo& type = TypeInfo());
    void analyzeCtorStart(CtorDecl& ctor);

    void analyzeFunc(Func& func);
    void analyzeSpawn(SpawnStmt& spawn);
    void analyzeLambda(LambdaExpr& lambda);
    void analyzeAwait(AwaitExpr& expr);
    void markAsyncParams(Scope* bodyScope, const ParamList* params);
    bool inAsync = false;        // 正在分析 async 函数或 async 块的函数体（嵌套的普通函数里为 false）
    bool nextBodyAsync = false;  // 下一个 analyzeBody 是 async 的
    bool allowAsyncCall = false; // 正在分析 await 的操作数：可以调用 async 函数
    int awaitCounter = 0;
    void analyzeDefer(DeferStmt& defer);
    // 在新的捕获环境中分析函数体
    void reportMissingReturn(const ASTNode& owner, const StmtList* body, const TypeInfo& type);
    void analyzeBody(Scope*& bodyScope, std::vector<SymbolInfo*>& captures, bool shared, const ParamList* params,
                     const StmtList* body, ReturnKind kind, const TypeInfo& type, const ASTNode* owner = nullptr);
    void analyzeSelect(SelectStmt& select);
    void analyzeMatch(MatchStmt& match);
    void analyzeReturn(ReturnStmt& stmt);
    void analyzeMultiDeclare(MultiDeclareStmt& stmt);
    void analyzeMultiAssign(MultiAssignStmt& stmt);
    TypeInfo analyzeMultiValue(const ASTNode& node, Expr& expr, size_t count);
    void analyzeStmt(Stmt& stmt);
    void analyzeStmts(const StmtList* list);
    void analyzeExpr(Expr& expr);
    void analyzeTry(TryExpr& expr);
    void analyzeSuper(SuperCallExpr& call);
    void analyzeNew(NewExpr& expr);
    void analyzeForIn(ForInStmt& stmt);
    void analyzeList(ListExpr& list);
    void analyzePrintable(std::unique_ptr<Expr>& expr, const FormatSpec& spec);
    void expandReadln(std::unique_ptr<Expr>& expr, size_t count);
    bool reportUnknownMember(const ASTNode& node, const Expr* target, const std::string& member);
    void analyzeMemberAccess(MemberAccessExpr& member);
    void analyzeIdent(IdentExpr& ident);
    void useFunctionAsValue(const ASTNode& node, SymbolInfo& function);
    void analyzeArgs(const ASTNode& node, const ArgList* args, const std::vector<TypeInfo>* paramTypes);
    void analyzeCall(FuncCallExpr& call);
    void analyzeFunctionCall(const ASTNode& node, SymbolInfo& function, const std::string& name, const ArgList* args);
    void analyzeValueCall(const ASTNode& node, const TypeInfo& type, const ArgList* args);
    void analyzeMethodCall(MethodCallExpr& call);
    void analyzeTarget(Expr& target, const std::string& message); // 将被写入的左值
    TypeInfo analyzeChannel(Expr& channel, const ASTNode& node, const std::string& message);
    void analyzeBoolExpr(BoolExpr& boolExpr);
    // name 是导入的模块时返回其中的成员，否则返回 nullptr
    SymbolInfo* moduleMember(const Expr* target, const std::string& member);
    const std::vector<TypeInfo>* findCtor(const std::string& className, size_t paramCount) const;

    void addCapture(const std::vector<CaptureFrame>& frames, SymbolInfo* symbol, Scope* declScope);
    void resolveIndirectCaptures();

    void declareSymbol(const std::string& name, const SymbolInfo& info);
    // 声明变量，同一作用域内重名时报错
    void declareVariable(const ASTNode& node, const std::string& name, const TypeInfo& type);
    void declareParams(const ParamList* params);

    bool checkSameScopeSymbolExists(const std::string& name);

    Scope* findSymbolScope(const std::string& name);

    Scope* enterScope();
    void exitScope();
    void reportError(const ASTNode& node, const std::string& msg);
};
