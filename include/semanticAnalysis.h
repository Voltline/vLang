#pragma once
#include <string>
#include <vector>
#include <unordered_map>
#include "symbol.h"
#include "ast.h"

class SemanticAnalyzer
{
public:
    void analyze(Program& program);
    std::unique_ptr<Scope> rootScope = nullptr;
private:
    // 会产生独立执行环境的代码块：嵌套函数（按引用捕获）与 spawn 块（按值捕获）
    struct CaptureFrame {
        Scope* scope;
        std::vector<SymbolInfo*>* captures;
        bool byReference;
    };
    // 一次函数调用及其所在的捕获帧：调用方需要能提供被调函数捕获的变量
    struct CallSite {
        std::vector<CaptureFrame> frames;
        const Func* callee;
    };
    enum class ReturnKind { None, Plain, Value }; // 不可 return / 仅 return; / 可带返回值

    Scope* currentScope = nullptr;
    int loopDepth = 0; // 循环嵌套深度（用于 break 校验）
    ReturnKind returnKind = ReturnKind::None;
    std::vector<CaptureFrame> captureFrames;
    std::vector<CallSite> callSites;
    std::unordered_map<SymbolInfo*, Scope*> capturedFrom; // 被捕获符号的声明作用域
    std::unordered_map<std::string, ClassDecl*> classDecls; // 已注册的类声明
    ClassDecl* currentClass = nullptr;
    Scope* classScope = nullptr; // 当前类的字段作用域

    void analyzeClass(ClassDecl& cls);
    void analyzeMember(ASTNode& member, Scope*& bodyScope, ParamList* params, StmtList* body,
                       Expr* returnValue, ReturnKind kind);
    void checkClassLayouts(Program& program);

    void analyzeProgram(Program& program);
    void analyzeFunc(Func& func);
    void analyzeSpawn(SpawnStmt& spawn);
    void analyzeSelect(SelectStmt& select);
    void analyzeStmt(Stmt& stmt);
    void analyzeStmts(const StmtList* list);
    void analyzeExpr(Expr& expr);
    void analyzeIdent(IdentExpr& ident);
    void analyzeArgs(const ASTNode& node, const ArgList* args, const std::vector<TypeInfo>* paramTypes);
    void analyzeCall(const ASTNode& node, const std::string& name, const ArgList* args);
    void analyzeMethodCall(const MethodCallExpr& call);
    void analyzeTarget(Expr& target, const std::string& message); // 将被写入的左值
    TypeInfo analyzeChannel(Expr& channel, const ASTNode& node, const std::string& message);
    void analyzeBoolExpr(BoolExpr& boolExpr);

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
