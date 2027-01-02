%locations
%define parse.error verbose
%define lr.type ielr
%glr-parser
%expect 0
%code requires {
#include "ast.h"
struct ClassMemberAggregate;
struct TopLevelAggregate;
struct SelectCase;
}

%{
#include "ast.h"
#include "codegen_utils.h"
#include "comptime.h"
#include "errorReporter.h"
#include "symbol.h"
#include <memory>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <algorithm>
#include <iterator>
extern int yydebug;
extern int yylineno;
extern int yycolumn;
extern int yyleng;
extern char* yytext;
extern bool hasError;

int yylex();
int lexerDepth(); // 当前括号嵌套深度
void yyerror(const char* s);
struct ClassMemberAggregate {
    std::vector<std::unique_ptr<FieldDecl>> fields;
    std::vector<std::unique_ptr<MethodDecl>> methods;
    std::vector<std::unique_ptr<CtorDecl>> ctors;
    std::unique_ptr<DtorDecl> dtor;
};
struct TopLevelAggregate {
    std::vector<ImportDecl> imports;
    std::vector<std::unique_ptr<EnumDecl>> enums;
    std::vector<std::unique_ptr<ClassDecl>> classes;
    std::vector<std::unique_ptr<ExternFuncDecl>> externFuncs;
    std::vector<std::unique_ptr<Func>> functions;
    std::vector<std::unique_ptr<DeclareStmt>> constDecls;
    std::vector<std::unique_ptr<InterfaceDecl>> interfaces;
};
extern Program* rootProgram;

using ExprList = std::vector<std::unique_ptr<Expr>>;

// 记录节点在源码中的位置范围
template <typename Node, typename Location>
static Node* at(const Location& loc, Node* node)
{
    node->lineno = loc.first_line;
    node->column = loc.first_column;
    node->endLine = loc.last_line;
    node->endColumn = loc.last_column;
    return node;
}

template <typename Location>
static Expr* binary(const Location& loc, char op, Expr* lhs, Expr* rhs)
{
    return at(loc, new BinaryExpr{ op, std::unique_ptr<Expr>(lhs), std::unique_ptr<Expr>(rhs) });
}

template <typename Location>
static Expr* compare(const Location& loc, const char* op, Expr* lhs, Expr* rhs)
{
    return at(loc, new BoolExpr{ op, std::unique_ptr<Expr>(lhs), std::unique_ptr<Expr>(rhs) });
}

// spawn 的选项：on: 执行器，qos: 类别；其余名字报错。qos 缺省为 qos.unspecified
template <typename Location>
static void spawnOptions(const Location& loc, ArgList* args, std::unique_ptr<Expr>& on, std::unique_ptr<Expr>& qos)
{
    if (!args) return;
    for (size_t i = 0; i < args->args.size(); ++i) {
        const std::string name = i < args->names.size() ? args->names[i] : "";
        if (name == "on" && !on) {
            on = std::move(args->args[i]);
        } else if (name == "qos" && !qos) {
            qos = std::move(args->args[i]);
        } else {
            reportErrorAt("语法分析", loc.first_line, loc.first_column, "spawn(...) 只接受具名参数 on: 执行器 和 qos: 类别");
        }
    }
    delete args;
}

template <typename Location>
static Expr* unspecifiedQos(const Location& loc)
{
    return at(loc, new FuncCallExpr(std::make_unique<IdentExpr>("__qos_unspecified"), nullptr));
}

template <typename Location>
static Stmt* spawnWithOptions(const Location& loc, ArgList* args, StmtList* body)
{
    std::unique_ptr<Expr> on, qos;
    spawnOptions(loc, args, on, qos);
    std::vector<std::unique_ptr<Expr>> list;
    list.emplace_back(at(loc, new JobExpr(std::unique_ptr<StmtList>(body))));
    list.emplace_back(qos ? qos.release() : unspecifiedQos(loc));
    Expr* call = nullptr;
    if (on) {
        call = at(loc, new MethodCallExpr(std::move(on), std::make_unique<IdentExpr>("submit"),
                                          std::make_unique<ArgList>(std::move(list))));
    } else {
        call = at(loc, new FuncCallExpr(std::make_unique<IdentExpr>("__spawn_qos"), std::make_unique<ArgList>(std::move(list))));
    }
    auto* stmt = new ExprStmt(std::unique_ptr<Expr>(call));
    stmt->lineno = loc.first_line;
    stmt->column = loc.first_column;
    return stmt;
}

// spawn -> T { ... }：函数体包成 func() -> T，捕获按 spawn 的规则检查
template <typename Location>
static Expr* spawnTask(const Location& loc, ArgList* args, TypeInfo* result, StmtList* body)
{
    std::unique_ptr<Expr> on, qos;
    spawnOptions(loc, args, on, qos);
    auto* lambda = new LambdaExpr(nullptr, std::unique_ptr<StmtList>(body), *result);
    lambda->sendable = true;
    std::vector<std::unique_ptr<Expr>> list;
    if (on) list.push_back(std::move(on));
    else list.emplace_back(at(loc, new FuncCallExpr(std::make_unique<IdentExpr>("__default_executor"), nullptr)));
    list.emplace_back(qos ? qos.release() : unspecifiedQos(loc));
    list.emplace_back(at(loc, lambda));
    auto* call = new FuncCallExpr(std::make_unique<IdentExpr>("__spawn_task"), std::make_unique<ArgList>(std::move(list)));
    call->typeArgs.push_back(*result);
    delete result;
    return at(loc, call);
}

// ===== async / await =====
static TypeInfo makeType(SymbolKind kind, int intBits, bool isUnsigned, int floatBits);
// async 的结果放进 task<T>；没有结果时是 task<bool>，结果不用
static TypeInfo asyncElem(const TypeInfo& result)
{
    if (result.isVoid) return makeType(SymbolKind::Int, 1, true, 32);
    return result;
}

// async 函数与 async 块的两个隐藏参数：执行上下文（在哪个执行器上恢复）和结果的 task
static void addAsyncParams(ParamList*& params, const TypeInfo& result)
{
    if (!params) params = new ParamList({});
    TypeInfo ctxType{ SymbolKind::Class, {}, 1, false, "__AsyncCtx" };
    TypeInfo taskType{ SymbolKind::Class, {}, 1, false, "task" };
    taskType.typeParams.push_back(asyncElem(result));
    params->params.push_back(std::make_unique<IdentExpr>("__actx", ctxType));
    params->params.push_back(std::make_unique<IdentExpr>("__atask", taskType));
    if (!params->defaults.empty()) params->defaults.resize(params->params.size());
}

// 没有结果的 async 函数体执行到末尾时也要交出结果（return 由语义分析换成 __atask.__finish(true)）
static void addTrailingReturn(StmtList* body, const TypeInfo& result)
{
    if (result.isVoid) body->stmts.push_back(std::make_unique<ReturnStmt>(nullptr));
}

template <typename Location>
static Func* asyncFunc(const Location& loc, std::string* name, ParamList* params, TypeInfo* result, StmtList* body)
{
    addAsyncParams(params, *result);
    addTrailingReturn(body, *result);
    TypeInfo none = makeType(SymbolKind::Invalid, 32, false, 32);
    none.isVoid = true;
    auto* f = new Func(std::make_unique<IdentExpr>(*name), std::unique_ptr<ParamList>(params), std::unique_ptr<StmtList>(body), nullptr, none);
    f->isAsync = true;
    f->asyncResult = *result;
    delete name;
    delete result;
    return at(loc, f);
}

// async(on: ex, qos: q) -> T { ... }：函数体编成协程，交给 __async_task 在执行器上启动，得到 task<T>
template <typename Location>
static Expr* asyncTask(const Location& loc, ArgList* args, TypeInfo* result, StmtList* body)
{
    std::unique_ptr<Expr> on, qos;
    spawnOptions(loc, args, on, qos);
    TypeInfo none = makeType(SymbolKind::Invalid, 32, false, 32);
    none.isVoid = true;
    const TypeInfo res = result ? *result : none;
    ParamList* params = nullptr;
    addAsyncParams(params, res);
    addTrailingReturn(body, res);
    auto* lambda = new LambdaExpr(std::unique_ptr<ParamList>(params), std::unique_ptr<StmtList>(body), none);
    lambda->sendable = true;
    lambda->isAsync = true;
    lambda->asyncResult = res;
    std::vector<std::unique_ptr<Expr>> list;
    if (on) list.push_back(std::move(on));
    else list.emplace_back(at(loc, new FuncCallExpr(std::make_unique<IdentExpr>("__default_executor"), nullptr)));
    list.emplace_back(qos ? qos.release() : unspecifiedQos(loc));
    list.emplace_back(at(loc, lambda));
    auto* call = new FuncCallExpr(std::make_unique<IdentExpr>("__async_task"), std::make_unique<ArgList>(std::move(list)));
    call->typeArgs.push_back(asyncElem(res));
    delete result;
    return at(loc, call);
}

template <typename Location>
static Stmt* asyncStmt(const Location& loc, ArgList* args, StmtList* body)
{
    auto* stmt = new ExprStmt(std::unique_ptr<Expr>(asyncTask(loc, args, nullptr, body)));
    stmt->lineno = loc.first_line;
    stmt->column = loc.first_column;
    return stmt;
}

// 作为条件使用的表达式：数值与指针为"非零即真"
static std::unique_ptr<BoolExpr> toBool(Expr* expr)
{
    if (auto* condition = dynamic_cast<BoolExpr*>(expr)) return std::unique_ptr<BoolExpr>(condition);
    auto* condition = new BoolExpr{ "!=", std::unique_ptr<Expr>(expr), std::make_unique<NumberExpr>(0) };
    condition->lineno = expr->lineno;
    condition->column = expr->column;
    return std::unique_ptr<BoolExpr>(condition);
}

template <typename Location>
static Expr* logical(const Location& loc, const char* op, Expr* lhs, Expr* rhs)
{
    return at(loc, new BoolExpr{ op, toBool(lhs), toBool(rhs) });
}

// 单个表达式保持原样，多个表达式组成多值
template <typename Location>
static Expr* packValues(const Location& loc, ExprList* list)
{
    std::unique_ptr<ExprList> values(list);
    if (values->size() == 1) return values->front().release();
    return at(loc, new TupleExpr(std::move(*values)));
}

static TypeInfo makeType(SymbolKind kind, int intBits = 32, bool isUnsigned = false, int floatBits = 32)
{
    TypeInfo type{ kind, {}, 0, kind == SymbolKind::Float };
    type.intBits = intBits;
    type.isUnsigned = isUnsigned;
    type.floatBits = floatBits;
    return type;
}

static TypeInfo* genericType(SymbolKind kind, TypeInfo* first, TypeInfo* second = nullptr)
{
    auto* type = new TypeInfo(makeType(kind));
    type->typeParams.push_back(*first);
    if (second) type->typeParams.push_back(*second);
    delete first;
    delete second;
    return type;
}

// error("...") 创建内建的 error 对象，print 与 readln 由编译器处理，其余为函数调用
template <typename Location>
static Expr* makeCall(const Location& loc, std::string* name, ArgList* args)
{
    std::unique_ptr<ArgList> arguments(args);
    auto ident = std::unique_ptr<IdentExpr>(at(loc, new IdentExpr(*name)));
    delete name;
    const std::string& callee = ident->ident;
    if (callee == "error") return at(loc, new NewExpr(std::move(ident), std::move(arguments)));
    if (callee == "print" || callee == "println" || callee == "eprint" || callee == "eprintln") {
        ExprList values;
        if (arguments) values = std::move(arguments->args);
        return at(loc, new PrintExpr(std::move(values), callee.ends_with("ln"), callee[0] == 'e'));
    }
    if (callee == "readln") {
        if (arguments) reportErrorAt("语法分析", loc.first_line, loc.first_column, "readln() 不需要参数");
        return at(loc, new ReadlnExpr());
    }
    return at(loc, new FuncCallExpr(std::move(ident), std::move(arguments)));
}

// callee(args)：按被调用者的形式生成函数调用、方法调用或函数值调用
template <typename Location>
static Expr* makeCallOf(const Location& loc, Expr* callee, ArgList* args)
{
    std::unique_ptr<ArgList> arguments(args);
    if (auto* ident = dynamic_cast<IdentExpr*>(callee); ident && ident->ident != "this") {
        Expr* result = makeCall(loc, new std::string(ident->ident), arguments.release());
        if (auto* call = dynamic_cast<FuncCallExpr*>(result)) {
            /* 名字本身的位置（工具按它查找名字） */
            call->name->lineno = ident->lineno;
            call->name->column = ident->column;
            call->name->endLine = ident->endLine;
            call->name->endColumn = ident->endColumn;
        }
        delete callee;
        return result;
    }
    if (auto* member = dynamic_cast<MemberAccessExpr*>(callee)) {
        Expr* result = new MethodCallExpr(std::move(member->target), std::move(member->member), std::move(arguments));
        result->lineno = member->lineno;
        result->column = member->column;
        delete callee;
        return result;
    }
    return at(loc, new ValueCallExpr(std::unique_ptr<Expr>(callee), std::move(arguments)));
}

// 位置实参在前、具名实参在后的实参表
static ArgList* mixedArgs(ExprList* positional, std::vector<std::pair<std::string, std::unique_ptr<Expr>>>* named)
{
    auto* args = new ArgList(positional ? std::move(*positional) : ExprList());
    delete positional;
    args->names.assign(args->args.size(), "");
    for (auto& [name, value] : *named) {
        args->names.push_back(name);
        args->args.push_back(std::move(value));
    }
    delete named;
    return args;
}

// 尾随闭包接在实参表最后
static ArgList* withTrailing(ArgList* args, Expr* closure)
{
    if (!args) args = new ArgList(ExprList());
    if (!args->names.empty()) args->names.push_back("");
    args->args.push_back(std::unique_ptr<Expr>(closure));
    args->trailing = true;
    return args;
}

// 形参表追加一个形参；def 是它的默认值（可为空）
static void addParam(ParamList* list, const std::string& name, const TypeInfo& type, Expr* def)
{
    list->params.push_back(std::make_unique<IdentExpr>(name, type));
    if (def || !list->defaults.empty()) {
        list->defaults.resize(list->params.size() - 1);
        list->defaults.push_back(std::unique_ptr<Expr>(def));
    }
}
%}

%union {
    long long num;
    double fnum;
    std::string* ident;
    std::string* strval;
    Expr* expr;
    ParamList* paramList; // 函数定义
    Stmt* stmt;
    StmtList* stmtList;
    Func* func;
    ExternFuncDecl* externFunc;
    TopLevelAggregate* topLevel;
    Program* program;
    FormatExpr* format;
    std::vector<std::unique_ptr<Func>>* funcList;
    ClassDecl* classDecl;
    std::vector<std::unique_ptr<ClassDecl>>* classList;
    FieldDecl* fieldDecl;
    MethodDecl* methodDecl;
    CtorDecl* ctorDecl;
    DtorDecl* dtorDecl;
    ClassMemberAggregate* classMembers;
    EnumDecl* enumDecl;
    std::vector<std::unique_ptr<EnumDecl>>* enumList;
    std::vector<std::string>* enumValues;
    std::vector<EnumVariant>* enumVariants;
    EnumVariant* enumVariant;
    ArgList* argList; // 函数调用与output共用
    std::vector<int>* dims; // 数组维度信息
    TypeInfo* typeInfo;  // 类型信息
    Func* nestedFuncStmt; // 嵌套函数定义语句
    std::vector<std::unique_ptr<Expr>>* exprList;
    std::vector<TypeInfo>* typeList;
    std::vector<std::pair<std::string, std::unique_ptr<Expr>>>* namedArgs;
    std::pair<std::string, std::unique_ptr<Expr>>* namedArg;
    SelectCase* selectCase;
    std::vector<std::unique_ptr<SelectCase>>* selectCaseList;
    MatchPattern* matchPattern;
    std::vector<MatchPattern>* matchPatternList;
    MatchArm* matchArm;
    std::vector<MatchArm>* matchArmList;
    InterfaceDecl* interfaceDecl;
    InterfaceMethod* interfaceMethod;
}

%debug

%type <program> input

%type <func> func
%type <externFunc> extern_func_decl
%type <enumValues> feature_list
%type <topLevel> top_level_list top_level_item top_level_opt_list top_level_at_if
%type <stmtList> stmt_at_if
%type <num> comptime_cond
%type <stmt> top_const_decl
%type <typeInfo> opt_return_type
%type <classDecl> class_def struct_def union_def
%type <interfaceDecl> interface_def interface_body
%type <interfaceMethod> interface_method
%type <typeInfo> class_head opt_extends
%type <enumValues> opt_implements implements_list
%type <namedArgs> named_arg_list
%type <namedArg> named_arg
%type <classMembers> class_member_list class_member
%type <fieldDecl> field_decl
%type <methodDecl> method_decl
%type <ctorDecl> ctor_decl
%type <dtorDecl> dtor_decl
%type <enumDecl> enum_def
%type <enumVariants> enum_value_list
%type <enumVariant> enum_variant
%type <paramList> param_list
%type <argList> arg_list

%type <argList> opt_args
%type <paramList> opt_params

%type <stmt> simple_stmt
%type <stmt> block_stmt
%type <stmtList> stmt_list
%type <stmt> declare_stmt
%type <stmt> assign_stmt
%type <stmt> if_stmt
%type <stmt> while_stmt
%type <stmt> for_stmt
%type <stmt> for_in_stmt
%type <nestedFuncStmt> nested_func_stmt generic_func
%type <selectCase> select_case
%type <selectCaseList> select_case_list
%type <stmt> match_stmt
%type <matchArm> match_arm
%type <matchArmList> match_arm_list
%type <matchPattern> match_pattern
%type <matchPatternList> match_pattern_list

%type <expr> expr trailing_closure
%type <format> fstring_parts
%type <exprList> expr_list
%type <enumValues> name_list
%type <ident> dotted_name compound_assign operator_symbol

%type <dims> dim_list
%type <typeInfo> type_info qualified_type
%type <typeInfo> base_type scalar_type
%type <typeList> type_list opt_type_list type_param_list
%type <typeInfo> type_param
%type <ident> generic_name member_name

%token <num> NUMBER
%token <fnum> FLOATNUMBER
%token <strval> STRING_LITERAL FSTR_TEXT FSTR_SPEC
%token <num> CHAR_LITERAL
%token <ident> IDENT
%token <ident> GENERIC_IDENT /* 紧跟类型实参的名字 */
%token <ident> SYNC_KW /* atomic mutex rwlock condvar once cancel_token */

%token FUNC EXTERN EXPORT_KW AT_SECTION AT_LINK_NAME AT_TARGET_FEATURE AT_DISPATCH ELLIPSIS LET IF ELSE WHILE FOR RETURN NIL INTSIGN I8SIGN I16SIGN I32SIGN I64SIGN ISIZESIGN U8SIGN U16SIGN U32SIGN U64SIGN USIZESIGN BOOLSIGN BYTESIGN VOIDSIGN FLOATSIGN F32SIGN F64SIGN STRINGSIGN CONST_KW READONLY_KW AT_IF CLASS STRUCT_KW UNION_KW AT_PACKED AT_ALIGN EXTENDS THIS NEW DELETE BREAK CONTINUE TRUE_KW FALSE_KW ENUM IMPORT SELECT MATCH_KW CASE DEFAULT
%token TYPENAME_KW FIELDCOUNT METHODCOUNT FIELDNAME METHODNAME INVOKE SIZEOF_KW ALIGNOF_KW OFFSETOF_KW
%token INTERFACE IMPLEMENTS OPERATOR PUB
%token VECTOR MAP DEQUE QUEUE CHANNEL SPAN_KW RAWPTR_KW UNSAFE_KW ASM_KW SPAWN IN WEAK SIMD_KW JOB_BLOCK ASYNC AWAIT
%token FSTR_BEGIN FSTR_OPEN FSTR_CLOSE FSTR_END
%token ARROW
%token ASSIGN PLUS_ASSIGN MINUS_ASSIGN STAR_ASSIGN DIV_ASSIGN MOD_ASSIGN AND_ASSIGN OR_ASSIGN XOR_ASSIGN SHL_ASSIGN SHR_ASSIGN
%token DEFER OVERRIDE SUPER
%token RPAREN LBRACE RBRACE RBRACKET COLON SEMICOLON COMMA

/* 优先级由低到高 */
%left OR
%left AND
%right NOT
%nonassoc EQ NEQ LT LE GT GE
%left PIPE
%left CARET
%left ANDSIGN
%left SHL SHR
%left PLUS MINUS
%left STAR DIVIDE MOD
%right UNARY TILDE TRY AWAIT
%left DOT
%right DEREF
%left LPAREN LBRACKET

%%
input:
    top_level_opt_list
    {
        $$ = at(@1, new Program(std::make_unique<IdentExpr>("vLangProgram"),
                                std::move($1->imports),
                                std::move($1->classes),
                                std::move($1->enums),
                                std::move($1->functions),
                                std::move($1->externFuncs),
                                std::move($1->constDecls)));
        $$->interfaces = std::move($1->interfaces);
        rootProgram = $$;
        delete $1;
    }
    ;

top_level_opt_list
    : %empty
    {
        $$ = new TopLevelAggregate();
    }
    | top_level_list
    {
        $$ = $1;
    }
    ;

top_level_list
    : top_level_item
    {
        $$ = $1;
    }
    | top_level_list top_level_item
    {
        $$ = $1;
        for (auto& imp : $2->imports) $$->imports.push_back(std::move(imp));
        for (auto& e : $2->enums) $$->enums.push_back(std::move(e));
        for (auto& c : $2->classes) $$->classes.push_back(std::move(c));
        for (auto& ef : $2->externFuncs) $$->externFuncs.push_back(std::move(ef));
        for (auto& f : $2->functions) $$->functions.push_back(std::move(f));
        for (auto& cd : $2->constDecls) $$->constDecls.push_back(std::move(cd));
        for (auto& i : $2->interfaces) $$->interfaces.push_back(std::move(i));
        delete $2;
    }
    ;

top_level_item
    : IMPORT dotted_name SEMICOLON
    {
        $$ = new TopLevelAggregate();
        $$->imports.push_back({ *$2, "", @2.first_line, @2.first_column });
        delete $2;
    }
    | IMPORT dotted_name IDENT IDENT SEMICOLON
    {
        /* import a.b as c;：as 只在这里有意义，不是关键字 */
        $$ = new TopLevelAggregate();
        if (*$3 != "as") {
            reportErrorAt("语法分析", @3.first_line, @3.first_column, "import 后面只能写 as 别名，例如 import " + *$2 + " as " + *$4 + ";");
        }
        $$->imports.push_back({ *$2, *$4, @2.first_line, @2.first_column });
        delete $2;
        delete $3;
        delete $4;
    }
    | enum_def
    {
        $$ = new TopLevelAggregate();
        $$->enums.push_back(std::unique_ptr<EnumDecl>($1));
    }
    | class_def
    {
        $$ = new TopLevelAggregate();
        $$->classes.push_back(std::unique_ptr<ClassDecl>($1));
    }
    | struct_def
    {
        $$ = new TopLevelAggregate();
        $$->classes.push_back(std::unique_ptr<ClassDecl>($1));
    }
    | union_def
    {
        $$ = new TopLevelAggregate();
        $$->classes.push_back(std::unique_ptr<ClassDecl>($1));
    }
    | extern_func_decl
    {
        $$ = new TopLevelAggregate();
        $$->externFuncs.push_back(std::unique_ptr<ExternFuncDecl>($1));
    }
    | interface_def
    {
        $$ = new TopLevelAggregate();
        $$->interfaces.push_back(std::unique_ptr<InterfaceDecl>($1));
    }
    | func
    {
        $$ = new TopLevelAggregate();
        $$->functions.push_back(std::unique_ptr<Func>($1));
    }
    | top_const_decl
    {
        $$ = new TopLevelAggregate();
        $$->constDecls.push_back(std::unique_ptr<DeclareStmt>(static_cast<DeclareStmt*>($1)));
    }
    | top_level_at_if
    {
        $$ = $1;
    }
    | PUB top_level_item
    {
        /* pub 让其他模块可以使用这些声明 */
        $$ = $2;
        if (!$$->imports.empty()) {
            reportErrorAt("语法分析", @1.first_line, @1.first_column, "import 不能写 pub");
        }
        for (auto& e : $$->enums) e->isPub = true;
        for (auto& c : $$->classes) c->isPub = true;
        for (auto& ef : $$->externFuncs) ef->isPub = true;
        for (auto& f : $$->functions) f->isPub = true;
        for (auto& cd : $$->constDecls) cd->isPub = true;
        for (auto& i : $$->interfaces) i->isPub = true;
    }
    | error SEMICOLON
    {
        yyerrok;
        $$ = new TopLevelAggregate();
    }
    | error RBRACE
    {
        yyerrok;
        $$ = new TopLevelAggregate();
    }
    ;

top_const_decl
    : CONST_KW IDENT ASSIGN expr SEMICOLON
    {
        TypeInfo inferred{ SymbolKind::Int, {} };
        inferred.isInferred = true;
        inferred.isConst = true;
        $$ = at(@1, new DeclareStmt(std::make_unique<IdentExpr>(*$2, inferred), std::unique_ptr<Expr>($4)));
        delete $2;
    }
    | CONST_KW IDENT COLON type_info ASSIGN expr SEMICOLON
    {
        $4->isConst = true;
        $$ = at(@1, new DeclareStmt(std::make_unique<IdentExpr>(*$2, *$4), std::unique_ptr<Expr>($6)));
        delete $2;
        delete $4;
    }
    ;

comptime_cond
    : TRUE_KW
    {
        $$ = 1;
    }
    | FALSE_KW
    {
        $$ = 0;
    }
    | IDENT
    {
        $$ = evalComptimeFlag(*$1) ? 1 : 0;
        delete $1;
    }
    | IDENT EQ STRING_LITERAL
    {
        $$ = evalComptimeEq(*$1, *$3) ? 1 : 0;
        delete $1;
        delete $3;
    }
    | IDENT NEQ STRING_LITERAL
    {
        $$ = evalComptimeEq(*$1, *$3) ? 0 : 1;
        delete $1;
        delete $3;
    }
    | NOT comptime_cond
    {
        $$ = !$2;
    }
    | comptime_cond AND comptime_cond
    {
        $$ = ($1 && $3) ? 1 : 0;
    }
    | comptime_cond OR comptime_cond
    {
        $$ = ($1 || $3) ? 1 : 0;
    }
    | LPAREN comptime_cond RPAREN
    {
        $$ = $2;
    }
    ;

top_level_at_if
    : AT_IF LPAREN comptime_cond RPAREN LBRACE top_level_opt_list RBRACE
    {
        if ($3) { $$ = $6; } else { delete $6; $$ = new TopLevelAggregate(); }
    }
    | AT_IF LPAREN comptime_cond RPAREN LBRACE top_level_opt_list RBRACE ELSE LBRACE top_level_opt_list RBRACE
    {
        if ($3) { $$ = $6; delete $10; } else { delete $6; $$ = $10; }
    }
    | AT_IF LPAREN comptime_cond RPAREN LBRACE top_level_opt_list RBRACE ELSE top_level_at_if
    {
        if ($3) { $$ = $6; delete $9; } else { delete $6; $$ = $9; }
    }
    ;

dotted_name
    : IDENT
    {
        $$ = $1;
    }
    | dotted_name DOT IDENT
    {
        $$ = $1;
        *$$ += "." + *$3;
        delete $3;
    }
    ;

extern_func_decl
    : extern_c FUNC IDENT LPAREN opt_params RPAREN opt_return_type SEMICOLON
    {
        $$ = at(@1, new ExternFuncDecl(std::make_unique<IdentExpr>(*$3), std::unique_ptr<ParamList>($5), *$7));
        delete $3;
        delete $7;
    }
    | extern_c FUNC IDENT LPAREN param_list COMMA ELLIPSIS RPAREN opt_return_type SEMICOLON
    {
        $$ = at(@1, new ExternFuncDecl(std::make_unique<IdentExpr>(*$3), std::unique_ptr<ParamList>($5), *$9));
        $$->isVariadic = true;
        delete $3;
        delete $9;
    }
    | AT_LINK_NAME LPAREN STRING_LITERAL RPAREN extern_func_decl
    {
        $$ = $5;
        $$->linkName = *$3;
        delete $3;
    }
    ;

extern_c
    : EXTERN STRING_LITERAL
    {
        if (*$2 != "C") reportErrorAt("语法分析", @2.first_line, @2.first_column, "只支持 extern \"C\"");
        delete $2;
    }
    | EXTERN
    {
        reportErrorAt("语法分析", @1.first_line, @1.first_column, "声明 C 函数写作 extern \"C\" func ...");
    }
    ;

enum_def
    : ENUM IDENT LBRACE enum_value_list opt_comma RBRACE
    {
        $$ = at(@1, new EnumDecl(*$2, makeType(SymbolKind::Int, 32, false), std::move(*$4)));
        delete $2;
        delete $4;
    }
    | ENUM IDENT COLON scalar_type LBRACE enum_value_list opt_comma RBRACE
    {
        $$ = at(@1, new EnumDecl(*$2, *$4, std::move(*$6)));
        delete $2;
        delete $4;
        delete $6;
    }
    ;

enum_variant
    : IDENT
    {
        $$ = new EnumVariant{ *$1, nullptr, {}, 0, @1.first_line, @1.first_column };
        delete $1;
    }
    | IDENT ASSIGN expr
    {
        $$ = new EnumVariant{ *$1, std::unique_ptr<Expr>($3), {}, 0, @1.first_line, @1.first_column };
        delete $1;
    }
    | IDENT LPAREN param_list opt_comma RPAREN
    {
        std::vector<std::pair<std::string, TypeInfo>> fields;
        for (const auto& p : $3->params) {
            fields.emplace_back(p->ident, p->type);
        }
        $$ = new EnumVariant{ *$1, nullptr, std::move(fields), 0, @1.first_line, @1.first_column };
        delete $1;
        delete $3;
    }
    ;

enum_value_list
    : enum_variant
    {
        $$ = new std::vector<EnumVariant>();
        $$->push_back(std::move(*$1));
        delete $1;
    }
    | enum_value_list COMMA enum_variant
    {
        $$ = $1;
        $$->push_back(std::move(*$3));
        delete $3;
    }
    ;

class_def:
    CLASS class_head opt_extends opt_implements LBRACE class_member_list RBRACE
    {
        std::unique_ptr<IdentExpr> base;
        if ($3) base.reset(at(@3, new IdentExpr($3->className)));
        $$ = at(@1, new ClassDecl(std::make_unique<IdentExpr>($2->className), std::move(base), std::move($6->fields), std::move($6->methods), std::move($6->ctors), std::move($6->dtor)));
        $$->typeParams = std::move($2->typeParams);
        if ($3) $$->baseTypeArgs = std::move($3->typeParams);
        for (const auto& name : *$4) $$->interfaces.push_back(std::unique_ptr<IdentExpr>(at(@4, new IdentExpr(name))));
        $$->declEndLine = @$.last_line;
        $$->declEndColumn = @$.last_column;
        delete $2;
        delete $3;
        delete $4;
        delete $6;
    }
    ;

/* 类名与可选的类型参数：Stack 或 Stack<T> */
class_head:
    IDENT
    {
        $$ = new TypeInfo{ SymbolKind::Class, {}, 1, false, *$1 };
        delete $1;
    }
    | GENERIC_IDENT LT type_param_list GT
    {
        $$ = new TypeInfo{ SymbolKind::Class, {}, 1, false, *$1 };
        $$->typeParams = std::move(*$3);
        delete $1;
        delete $3;
    }
    ;

opt_extends:
    %empty { $$ = nullptr; }
    | EXTENDS dotted_name
    {
        $$ = new TypeInfo{ SymbolKind::Class, {}, 1, false, *$2 };
        delete $2;
    }
    | EXTENDS generic_name LT type_list GT
    {
        $$ = new TypeInfo{ SymbolKind::Class, {}, 1, false, *$2 };
        $$->typeParams = std::move(*$4);
        delete $2;
        delete $4;
    }
    ;

opt_implements:
    %empty { $$ = new std::vector<std::string>(); }
    | IMPLEMENTS implements_list { $$ = $2; }
    ;

implements_list:
    dotted_name
    {
        $$ = new std::vector<std::string>{ *$1 };
        delete $1;
    }
    | implements_list COMMA dotted_name
    {
        $$ = $1;
        $$->push_back(*$3);
        delete $3;
    }
    ;

interface_def:
    INTERFACE IDENT LBRACE interface_body RBRACE
    {
        $$ = at(@1, $4);
        $$->name = *$2;
        delete $2;
    }
    ;

interface_body:
    %empty { $$ = new InterfaceDecl(); }
    | interface_body interface_method
    {
        $$ = $1;
        $$->methods.push_back(std::unique_ptr<InterfaceMethod>($2));
    }
    | interface_body PUB interface_method
    {
        reportErrorAt("语法分析", @2.first_line, @2.first_column, "接口方法不需要 pub；接口对外可见时，其方法自动可见");
        $$ = $1;
        $$->methods.push_back(std::unique_ptr<InterfaceMethod>($3));
    }
    ;

interface_method:
    FUNC member_name LPAREN opt_params RPAREN opt_return_type SEMICOLON
    {
        $$ = at(@1, new InterfaceMethod());
        $$->name = *$2;
        $$->params.reset($4);
        $$->returnType = *$6;
        delete $2;
        delete $6;
    }
    ;

struct_def:
    STRUCT_KW class_head opt_implements LBRACE class_member_list RBRACE
    {
        $$ = at(@1, new ClassDecl(std::make_unique<IdentExpr>($2->className), nullptr, std::move($5->fields), std::move($5->methods), std::move($5->ctors), std::move($5->dtor)));
        $$->isStruct = true;
        $$->typeParams = std::move($2->typeParams);
        for (const auto& name : *$3) $$->interfaces.push_back(std::unique_ptr<IdentExpr>(at(@3, new IdentExpr(name))));
        $$->declEndLine = @$.last_line;
        $$->declEndColumn = @$.last_column;
        delete $2;
        delete $3;
        delete $5;
    }
    | AT_PACKED struct_def
    {
        $$ = $2;
        $$->isPacked = true;
    }
    | AT_ALIGN LPAREN NUMBER RPAREN struct_def
    {
        $$ = $5;
        $$->customAlign = static_cast<uint64_t>($3);
    }
    ;

union_def:
    UNION_KW IDENT LBRACE class_member_list RBRACE
    {
        $$ = at(@1, new ClassDecl(std::make_unique<IdentExpr>(*$2), nullptr, std::move($4->fields), std::move($4->methods), std::move($4->ctors), std::move($4->dtor)));
        $$->isStruct = true;
        $$->isUnion = true;
        delete $2;
        delete $4;
    }
    | AT_ALIGN LPAREN NUMBER RPAREN union_def
    {
        $$ = $5;
        $$->customAlign = static_cast<uint64_t>($3);
    }
    ;

class_member_list
    : %empty
    {
        $$ = new ClassMemberAggregate();
    }
    | class_member_list class_member
    {
        $$ = $1;
        $$->fields.reserve($$->fields.size() + $2->fields.size());
        $$->methods.reserve($$->methods.size() + $2->methods.size());
        $$->ctors.reserve($$->ctors.size() + $2->ctors.size());
        if ($2->dtor && $$->dtor) {
            reportErrorAt("语法分析", @1.first_line, @1.first_column, "析构函数重复定义");
        } else if ($2->dtor) {
            $$->dtor = std::move($2->dtor);
        }
        std::move($2->fields.begin(), $2->fields.end(), std::back_inserter($$->fields));
        std::move($2->methods.begin(), $2->methods.end(), std::back_inserter($$->methods));
        std::move($2->ctors.begin(), $2->ctors.end(), std::back_inserter($$->ctors));
        delete $2;
    }
    ;

class_member
    : field_decl SEMICOLON
    {
        $$ = new ClassMemberAggregate();
        $$->fields.push_back(std::unique_ptr<FieldDecl>($1));
    }
    | method_decl
    {
        $$ = new ClassMemberAggregate();
        $$->methods.push_back(std::unique_ptr<MethodDecl>($1));
    }
    | OVERRIDE method_decl
    {
        $$ = new ClassMemberAggregate();
        $2->isOverride = true;
        $$->methods.push_back(std::unique_ptr<MethodDecl>($2));
    }
    | PUB method_decl
    {
        reportErrorAt("语法分析", @1.first_line, @1.first_column, "类方法不需要 pub；类或 struct 对外可见时，其成员自动可见");
        $$ = new ClassMemberAggregate();
        $$->methods.push_back(std::unique_ptr<MethodDecl>($2));
    }
    | PUB OVERRIDE method_decl
    {
        reportErrorAt("语法分析", @1.first_line, @1.first_column, "类方法不需要 pub；类或 struct 对外可见时，其成员自动可见");
        $$ = new ClassMemberAggregate();
        $3->isOverride = true;
        $$->methods.push_back(std::unique_ptr<MethodDecl>($3));
    }
    | PUB field_decl SEMICOLON
    {
        reportErrorAt("语法分析", @1.first_line, @1.first_column, "类字段不需要 pub；类或 struct 对外可见时，其成员自动可见");
        $$ = new ClassMemberAggregate();
        $$->fields.push_back(std::unique_ptr<FieldDecl>($2));
    }
    | PUB ctor_decl
    {
        reportErrorAt("语法分析", @1.first_line, @1.first_column, "构造函数不需要 pub；类对外可见时，其成员自动可见");
        $$ = new ClassMemberAggregate();
        $$->ctors.push_back(std::unique_ptr<CtorDecl>($2));
    }
    | ctor_decl
    {
        $$ = new ClassMemberAggregate();
        $$->ctors.push_back(std::unique_ptr<CtorDecl>($1));
    }
    | dtor_decl
    {
        $$ = new ClassMemberAggregate();
        $$->dtor.reset($1);
    }
    | error SEMICOLON
    {
        yyerrok;
        $$ = new ClassMemberAggregate();
    }
    ;

field_decl
    : LET member_name COLON qualified_type
    {
        /* readonly 字段只能在构造函数里赋值；字段类型本身不带 readonly */
        const bool readonlyField = $4->isReadonly;
        if ($4->isConst) {
            reportErrorAt("语法分析", @4.first_line, @4.first_column, "字段不能是 const；只在构造时赋值的字段请写 readonly");
        }
        $4->isReadonly = false;
        $4->isConst = false;
        $$ = new FieldDecl(std::make_unique<IdentExpr>(*$2, *$4), *$4);
        $$->isReadonly = readonlyField;
        $$->lineno = @1.first_line;
        $$->column = @1.first_column;
        delete $2;
        delete $4;
    }
    ;

method_decl
    : FUNC member_name LPAREN opt_params RPAREN opt_return_type LBRACE stmt_list RBRACE
    {
        $$ = at(@1, new MethodDecl(std::make_unique<IdentExpr>(*$2), std::unique_ptr<ParamList>($4), std::unique_ptr<StmtList>($8), nullptr, *$6));
        delete $2;
        delete $6;
    }
    | OPERATOR operator_symbol LPAREN opt_params RPAREN opt_return_type LBRACE stmt_list RBRACE
    {
        $$ = at(@1, new MethodDecl(std::make_unique<IdentExpr>("operator" + *$2), std::unique_ptr<ParamList>($4), std::unique_ptr<StmtList>($8), nullptr, *$6));
        $$->isOperator = true;
        delete $2;
        delete $6;
    }
    ;

/* 可重载的运算符：算术运算与下标 */
operator_symbol
    : PLUS                     { $$ = new std::string("+"); }
    | MINUS                    { $$ = new std::string("-"); }
    | STAR                     { $$ = new std::string("*"); }
    | DIVIDE                   { $$ = new std::string("/"); }
    | MOD                      { $$ = new std::string("%"); }
    | LBRACKET RBRACKET        { $$ = new std::string("[]"); }
    | LBRACKET RBRACKET ASSIGN { $$ = new std::string("[]="); }
    ;

ctor_decl
    : IDENT LPAREN opt_params RPAREN LBRACE stmt_list RBRACE
    {
        $$ = at(@1, new CtorDecl(std::make_unique<IdentExpr>(*$1), std::unique_ptr<ParamList>($3), std::unique_ptr<StmtList>($6)));
        delete $1;
    }
    ;

dtor_decl
    : TILDE IDENT LPAREN RPAREN LBRACE stmt_list RBRACE
    {
        $$ = at(@1, new DtorDecl(std::make_unique<IdentExpr>(*$2), std::unique_ptr<StmtList>($6)));
        delete $2;
    }
    ;

func:
    nested_func_stmt
    {
        $$ = $1;
    }
    | generic_func
    {
        $$ = $1;
    }
    | EXPORT_KW STRING_LITERAL func
    {
        if (*$2 != "C") reportErrorAt("语法分析", @2.first_line, @2.first_column, "只支持 export \"C\"");
        $$ = $3;
        $$->isExportC = true;
        delete $2;
    }
    | AT_SECTION LPAREN STRING_LITERAL RPAREN func
    {
        $$ = $5;
        $$->sectionName = *$3;
        delete $3;
    }
    | AT_LINK_NAME LPAREN STRING_LITERAL RPAREN func
    {
        $$ = $5;
        $$->linkName = *$3;
        delete $3;
    }
    | AT_TARGET_FEATURE LPAREN feature_list RPAREN func
    {
        /* @target_feature("v")、@target_feature("sve", "dotprod")：这个函数使用这些 CPU 扩展 */
        $$ = $5;
        $$->targetFeatures.insert($$->targetFeatures.begin(), $3->begin(), $3->end());
        $$->featureLine = @1.first_line;
        $$->featureColumn = @1.first_column;
        delete $3;
    }
    | AT_DISPATCH LPAREN feature_list RPAREN func
    {
        /* @dispatch("sve", "neon")：同一个函数体按每种扩展各编译一份，第一次调用时按 CPU 选定 */
        $$ = $5;
        $$->dispatchFeatures.insert($$->dispatchFeatures.begin(), $3->begin(), $3->end());
        $$->dispatchLine = @1.first_line;
        $$->dispatchColumn = @1.first_column;
        delete $3;
    }
    ;

feature_list:
    STRING_LITERAL
    {
        $$ = new std::vector<std::string>{ *$1 };
        delete $1;
    }
    | feature_list COMMA STRING_LITERAL
    {
        $$ = $1;
        $$->push_back(*$3);
        delete $3;
    }
    ;

generic_func:
    FUNC GENERIC_IDENT LT type_param_list GT LPAREN opt_params RPAREN opt_return_type LBRACE stmt_list RBRACE
    {
        /* func max<T>(a: T, b: T) -> T { ... }：按调用时的类型实参实例化 */
        $$ = at(@1, new Func(std::make_unique<IdentExpr>(*$2), std::unique_ptr<ParamList>($7), std::unique_ptr<StmtList>($11), nullptr, *$9));
        $$->typeParams = std::move(*$4);
        $$->declEndLine = @$.last_line;
        $$->declEndColumn = @$.last_column;
        delete $2;
        delete $4;
        delete $9;
    }
    ;

type_param_list:
    type_param
    {
        $$ = new std::vector<TypeInfo>{ *$1 };
        delete $1;
    }
    | type_param_list COMMA type_param
    {
        $$ = $1;
        $$->push_back(*$3);
        delete $3;
    }
    ;

type_param:
    IDENT
    {
        $$ = new TypeInfo{ SymbolKind::Class, {}, 1, false, *$1 };
        delete $1;
    }
    | IDENT COLON type_info
    {
        /* T: Shape：类型实参必须实现接口 Shape */
        $$ = new TypeInfo{ SymbolKind::Class, {}, 1, false, *$1 };
        $$->typeParams.push_back(*$3);
        delete $1;
        delete $3;
    }
    ;

/* 成员名（方法、字段、命名实参）：除了普通名字，类型名和多数关键字也可以用，
   例如 msg.int()、rect.union(other)。它们出现在 . 之后或 func / let 之后，不会和关键字本身混淆 */
member_name:
    IDENT       { $$ = $1; }
    | INTSIGN     { $$ = new std::string("int"); }
    | I8SIGN      { $$ = new std::string("i8"); }
    | I16SIGN     { $$ = new std::string("i16"); }
    | I32SIGN     { $$ = new std::string("i32"); }
    | I64SIGN     { $$ = new std::string("i64"); }
    | ISIZESIGN   { $$ = new std::string("isize"); }
    | U8SIGN      { $$ = new std::string("u8"); }
    | U16SIGN     { $$ = new std::string("u16"); }
    | U32SIGN     { $$ = new std::string("u32"); }
    | U64SIGN     { $$ = new std::string("u64"); }
    | USIZESIGN   { $$ = new std::string("usize"); }
    | BOOLSIGN    { $$ = new std::string("bool"); }
    | BYTESIGN    { $$ = new std::string("byte"); }
    | VOIDSIGN    { $$ = new std::string("void"); }
    | FLOATSIGN   { $$ = new std::string("float"); }
    | F32SIGN     { $$ = new std::string("f32"); }
    | F64SIGN     { $$ = new std::string("f64"); }
    | STRINGSIGN  { $$ = new std::string("string"); }
    | STRUCT_KW   { $$ = new std::string("struct"); }
    | UNION_KW    { $$ = new std::string("union"); }
    | CLASS       { $$ = new std::string("class"); }
    | ENUM        { $$ = new std::string("enum"); }
    | INTERFACE   { $$ = new std::string("interface"); }
    | IMPORT      { $$ = new std::string("import"); }
    | MATCH_KW    { $$ = new std::string("match"); }
    | SELECT      { $$ = new std::string("select"); }
    | CASE        { $$ = new std::string("case"); }
    | DEFAULT     { $$ = new std::string("default"); }
    | NEW         { $$ = new std::string("new"); }
    | DELETE      { $$ = new std::string("delete"); }
    | SPAWN       { $$ = new std::string("spawn"); }
    | DEFER       { $$ = new std::string("defer"); }
    | IN          { $$ = new std::string("in"); }
    | WEAK        { $$ = new std::string("weak"); }
    | UNSAFE_KW   { $$ = new std::string("unsafe"); }
    | ASM_KW      { $$ = new std::string("asm"); }
    | EXTERN      { $$ = new std::string("extern"); }
    | TYPENAME_KW { $$ = new std::string("typename"); }
    | SIZEOF_KW   { $$ = new std::string("sizeof"); }
    | ALIGNOF_KW  { $$ = new std::string("alignof"); }
    | OFFSETOF_KW { $$ = new std::string("offsetof"); }
    | FIELDCOUNT  { $$ = new std::string("fieldcount"); }
    | METHODCOUNT { $$ = new std::string("methodcount"); }
    | FIELDNAME   { $$ = new std::string("fieldname"); }
    | METHODNAME  { $$ = new std::string("methodname"); }
    | INVOKE      { $$ = new std::string("invoke"); }
    | IMPLEMENTS  { $$ = new std::string("implements"); }
    | EXTENDS     { $$ = new std::string("extends"); }
    | OPERATOR    { $$ = new std::string("operator"); }
    | OVERRIDE    { $$ = new std::string("override"); }
    | PUB         { $$ = new std::string("pub"); }
    ;

generic_name:
    GENERIC_IDENT
    {
        $$ = $1;
    }
    | dotted_name DOT GENERIC_IDENT
    {
        $$ = $1;
        *$$ += "." + *$3;
        delete $3;
    }
    ;

nested_func_stmt:
    FUNC IDENT LPAREN opt_params RPAREN opt_return_type LBRACE stmt_list RBRACE
    {
        $$ = at(@1, new Func(std::make_unique<IdentExpr>(*$2), std::unique_ptr<ParamList>($4), std::unique_ptr<StmtList>($8), nullptr, *$6));
        delete $2;
        delete $6;
    }
    | ASYNC FUNC IDENT LPAREN opt_params RPAREN opt_return_type LBRACE stmt_list RBRACE
    {
        /* async func f(...) -> T { ... }：里面可以 await；只能用 await 调用 */
        $$ = asyncFunc(@1, $3, $5, $7, $9);
    }
    ;

opt_return_type:
    %empty
    {
        /* 省略返回类型表示不返回值 */
        $$ = new TypeInfo(makeType(SymbolKind::Invalid));
        $$->isVoid = true;
    }
    | ARROW type_info
    {
        $$ = $2;
    }
    | ARROW LPAREN type_list RPAREN
    {
        $$ = new TypeInfo(makeTupleType(std::move(*$3)));
        delete $3;
    }
    ;

opt_params:
    %empty
    {
        $$ = nullptr;
    }
    | param_list
    {
        $$ = $1;
    }
    ;

param_list:
    IDENT
    {
        $$ = new ParamList(std::vector<std::unique_ptr<IdentExpr>>());
        addParam($$, *$1, TypeInfo{ SymbolKind::Int, {} }, nullptr);
        delete $1;
    }
    | IDENT COLON qualified_type
    {
        $$ = new ParamList(std::vector<std::unique_ptr<IdentExpr>>());
        addParam($$, *$1, *$3, nullptr);
        delete $1;
        delete $3;
    }
    | IDENT COLON qualified_type ASSIGN expr
    {
        /* 默认值：size: int = 8 */
        $$ = new ParamList(std::vector<std::unique_ptr<IdentExpr>>());
        addParam($$, *$1, *$3, $5);
        delete $1;
        delete $3;
    }
    | param_list COMMA IDENT
    {
        $$ = $1;
        addParam($$, *$3, TypeInfo{ SymbolKind::Int, {} }, nullptr);
        delete $3;
    }
    | param_list COMMA IDENT COLON qualified_type
    {
        $$ = $1;
        addParam($$, *$3, *$5, nullptr);
        delete $3;
        delete $5;
    }
    | param_list COMMA IDENT COLON qualified_type ASSIGN expr
    {
        $$ = $1;
        addParam($$, *$3, *$5, $7);
        delete $3;
        delete $5;
    }
    ;

block_stmt:
    if_stmt | while_stmt | for_stmt | for_in_stmt | match_stmt
    | SELECT LBRACE select_case_list RBRACE
    {
        $$ = new SelectStmt(std::move(*$3));
        $$->lineno = @1.first_line;
        $$->column = @1.first_column;
        delete $3;
    }
    | SPAWN LBRACE stmt_list RBRACE
    {
        $$ = new SpawnStmt(std::unique_ptr<StmtList>($3));
        $$->lineno = @1.first_line;
        $$->column = @1.first_column;
    }
    | SPAWN LPAREN named_arg_list opt_comma RPAREN LBRACE stmt_list RBRACE
    {
        /* spawn(on: ex, qos: q) { ... } 就是 ex.submit(job { ... }, q)；没有 on 时交给默认执行器 */
        $$ = spawnWithOptions(@1, mixedArgs(nullptr, $3), $7);
    }
    | DEFER LBRACE stmt_list RBRACE
    {
        $$ = at(@1, new DeferStmt(std::unique_ptr<StmtList>($3)));
    }
    | ASYNC LBRACE stmt_list RBRACE
    {
        /* async { ... }：在默认执行器上启动，里面可以 await；没有结果 */
        $$ = asyncStmt(@1, nullptr, $3);
    }
    | ASYNC LPAREN named_arg_list opt_comma RPAREN LBRACE stmt_list RBRACE
    {
        $$ = asyncStmt(@1, mixedArgs(nullptr, $3), $7);
    }
    | UNSAFE_KW LBRACE stmt_list RBRACE
    {
        $$ = at(@1, new UnsafeStmt(std::unique_ptr<StmtList>($3)));
    }
    | nested_func_stmt
    {
        $$ = $1;
    }
    ;

simple_stmt:
    declare_stmt | assign_stmt
    | expr
    {
        const bool isCall = dynamic_cast<FuncCallExpr*>($1) || dynamic_cast<MethodCallExpr*>($1)
            || dynamic_cast<ValueCallExpr*>($1) || dynamic_cast<SuperCallExpr*>($1) || dynamic_cast<TryExpr*>($1)
            || dynamic_cast<InvokeExpr*>($1) || dynamic_cast<NewExpr*>($1) || dynamic_cast<ReadlnExpr*>($1)
            || dynamic_cast<PrintExpr*>($1) || dynamic_cast<AwaitExpr*>($1);
        if (!isCall) {
            reportErrorAt("语法分析", @1.first_line, @1.first_column, "表达式的结果没有被使用，不能单独作为语句");
        }
        $$ = new ExprStmt(std::unique_ptr<Expr>($1));
        $$->lineno = $1->lineno;
        $$->column = $1->column;
    }
    | RETURN expr_list
    {
        $$ = at(@1, new ReturnStmt(std::unique_ptr<Expr>(packValues(@2, $2))));
    }
    | RETURN
    {
        $$ = at(@1, new ReturnStmt(nullptr));
    }
    | BREAK
    {
        $$ = at(@1, new BreakStmt());
    }
    | CONTINUE
    {
        $$ = at(@1, new ContinueStmt());
    }
    | DELETE expr
    {
        reportErrorSpan("语法分析", @1.first_line, @1.first_column, @2.last_line, @2.last_column,
                        "delete 已移除：对象在最后一个引用消失时自动释放；要提前释放，把引用置空", "x = nil;");
        $$ = at(@1, new DeleteStmt(std::unique_ptr<Expr>($2)));
    }
    | DEFER simple_stmt
    {
        std::vector<std::unique_ptr<Stmt>> body;
        body.push_back(std::unique_ptr<Stmt>($2));
        $$ = at(@1, new DeferStmt(std::make_unique<StmtList>(std::move(body))));
    }
    | ASM_KW LPAREN STRING_LITERAL RPAREN
    {
        $$ = at(@1, new AsmStmt(*$3, "", {}));
        delete $3;
    }
    | ASM_KW LPAREN STRING_LITERAL COMMA STRING_LITERAL RPAREN
    {
        $$ = at(@1, new AsmStmt(*$3, *$5, {}));
        delete $3;
        delete $5;
    }
    | ASM_KW LPAREN STRING_LITERAL COMMA STRING_LITERAL COMMA arg_list RPAREN
    {
        $$ = at(@1, new AsmStmt(*$3, *$5, std::move($7->args)));
        delete $3;
        delete $5;
        delete $7;
    }
    ;

stmt_list:
    %empty
    {
        $$ = new StmtList(std::vector<std::unique_ptr<Stmt>>());
    }
    | stmt_list simple_stmt SEMICOLON
    {
        $$ = $1;
        $$->stmts.push_back(std::unique_ptr<Stmt>($2));
    }
    | stmt_list block_stmt
    {
        $$ = $1;
        $$->stmts.push_back(std::unique_ptr<Stmt>($2));
    }
    | stmt_list block_stmt SEMICOLON
    {
        $$ = $1;
        $$->stmts.push_back(std::unique_ptr<Stmt>($2));
    }
    | stmt_list stmt_at_if
    {
        $$ = $1;
        for (auto& s : $2->stmts) $$->stmts.push_back(std::move(s));
        delete $2;
    }
    | stmt_list error SEMICOLON
    {
        yyerrok;
        $$ = $1;
    }
    ;

stmt_at_if:
    AT_IF LPAREN comptime_cond RPAREN LBRACE stmt_list RBRACE
    {
        if ($3) { $$ = $6; } else { delete $6; $$ = new StmtList(std::vector<std::unique_ptr<Stmt>>()); }
    }
    | AT_IF LPAREN comptime_cond RPAREN LBRACE stmt_list RBRACE ELSE LBRACE stmt_list RBRACE
    {
        if ($3) { $$ = $6; delete $10; } else { delete $6; $$ = $10; }
    }
    | AT_IF LPAREN comptime_cond RPAREN LBRACE stmt_list RBRACE ELSE stmt_at_if
    {
        if ($3) { $$ = $6; delete $9; } else { delete $6; $$ = $9; }
    }
    ;

declare_stmt:
    LET IDENT
    {
        $$ = at(@1, new DeclareStmt(std::make_unique<IdentExpr>(*$2, TypeInfo{ SymbolKind::Int, {} }), nullptr));
        delete $2;
    }
    | LET IDENT ASSIGN expr
    {
        if (*$2 == "_") {
            $$ = at(@1, new MultiDeclareStmt({ *$2 }, std::unique_ptr<Expr>($4)));
        } else {
            TypeInfo inferred{ SymbolKind::Int, {} };
            inferred.isInferred = true;
            $$ = at(@1, new DeclareStmt(std::make_unique<IdentExpr>(*$2, inferred), std::unique_ptr<Expr>($4)));
        }
        delete $2;
    }
    | LET IDENT COLON qualified_type
    {
        $$ = at(@1, new DeclareStmt(std::make_unique<IdentExpr>(*$2, *$4), nullptr));
        delete $2;
        delete $4;
    }
    | LET IDENT COLON qualified_type ASSIGN expr
    {
        $$ = at(@1, new DeclareStmt(std::make_unique<IdentExpr>(*$2, *$4), std::unique_ptr<Expr>($6)));
        delete $2;
        delete $4;
    }
    | CONST_KW IDENT ASSIGN expr
    {
        TypeInfo inferred{ SymbolKind::Int, {} };
        inferred.isInferred = true;
        inferred.isConst = true;
        $$ = at(@1, new DeclareStmt(std::make_unique<IdentExpr>(*$2, inferred), std::unique_ptr<Expr>($4)));
        delete $2;
    }
    | CONST_KW IDENT COLON type_info ASSIGN expr
    {
        $4->isConst = true;
        $$ = at(@1, new DeclareStmt(std::make_unique<IdentExpr>(*$2, *$4), std::unique_ptr<Expr>($6)));
        delete $2;
        delete $4;
    }
    | READONLY_KW IDENT ASSIGN expr
    {
        TypeInfo inferred{ SymbolKind::Int, {} };
        inferred.isInferred = true;
        inferred.isReadonly = true;
        $$ = at(@1, new DeclareStmt(std::make_unique<IdentExpr>(*$2, inferred), std::unique_ptr<Expr>($4)));
        delete $2;
    }
    | READONLY_KW IDENT COLON type_info ASSIGN expr
    {
        $4->isReadonly = true;
        $$ = at(@1, new DeclareStmt(std::make_unique<IdentExpr>(*$2, *$4), std::unique_ptr<Expr>($6)));
        delete $2;
        delete $4;
    }
    /* 多返回值与 channel 双值接收: let a, b = f(); let val, ok = ch.recv(); */
    | LET name_list ASSIGN expr_list
    {
        $$ = at(@1, new MultiDeclareStmt(std::move(*$2), std::unique_ptr<Expr>(packValues(@4, $4))));
        delete $2;
    }
    ;

name_list:
    IDENT COMMA IDENT
    {
        $$ = new std::vector<std::string>{ *$1, *$3 };
        delete $1;
        delete $3;
    }
    | name_list COMMA IDENT
    {
        $$ = $1;
        $$->push_back(*$3);
        delete $3;
    }
    ;

assign_stmt:
    expr ASSIGN expr
    {
        $$ = at(@2, new AssignStmt(std::unique_ptr<Expr>($1), std::unique_ptr<Expr>($3)));
    }
    | expr compound_assign expr
    {
        $$ = at(@2, new AssignStmt(std::unique_ptr<Expr>($1), std::unique_ptr<Expr>($3), *$2));
        delete $2;
    }
    | expr COMMA expr_list ASSIGN expr_list
    {
        ExprList targets;
        targets.push_back(std::unique_ptr<Expr>($1));
        for (auto& target : *$3) targets.push_back(std::move(target));
        delete $3;
        $$ = at(@4, new MultiAssignStmt(std::move(targets), std::unique_ptr<Expr>(packValues(@5, $5))));
    }
    ;

compound_assign:
    PLUS_ASSIGN    { $$ = new std::string("+"); }
    | MINUS_ASSIGN { $$ = new std::string("-"); }
    | STAR_ASSIGN  { $$ = new std::string("*"); }
    | DIV_ASSIGN   { $$ = new std::string("/"); }
    | MOD_ASSIGN   { $$ = new std::string("%"); }
    | AND_ASSIGN   { $$ = new std::string("&"); }
    | OR_ASSIGN    { $$ = new std::string("|"); }
    | XOR_ASSIGN   { $$ = new std::string("^"); }
    | SHL_ASSIGN   { $$ = new std::string("l"); }
    | SHR_ASSIGN   { $$ = new std::string("r"); }
    ;

if_stmt:
    IF LPAREN expr RPAREN LBRACE stmt_list RBRACE
    {
        $$ = new IfStmt{
            toBool($3), std::unique_ptr<StmtList>($6), nullptr
        };
        $$->lineno = @1.first_line;
        $$->column = @1.first_column;
    }
    | IF LPAREN expr RPAREN LBRACE stmt_list RBRACE ELSE LBRACE stmt_list RBRACE
    {
        $$ = new IfStmt{
            toBool($3), std::unique_ptr<StmtList>($6), std::unique_ptr<StmtList>($10)
        };
        $$->lineno = @1.first_line;
        $$->column = @1.first_column;
    }
    | IF LPAREN expr RPAREN LBRACE stmt_list RBRACE ELSE if_stmt
    {
        std::vector<std::unique_ptr<Stmt>> elseStmts;
        elseStmts.push_back(std::unique_ptr<Stmt>($9));
        $$ = new IfStmt{
            toBool($3),
            std::unique_ptr<StmtList>($6),
            std::make_unique<StmtList>(std::move(elseStmts))
        };
        $$->lineno = @1.first_line;
        $$->column = @1.first_column;
    }
    ;

while_stmt:
    WHILE LPAREN expr RPAREN LBRACE stmt_list RBRACE
    {
        $$ = new WhileStmt{
            toBool($3), std::unique_ptr<StmtList>($6)
        };
        $$->lineno = @1.first_line;
        $$->column = @1.first_column;
    }
    ;

for_stmt:
    FOR LPAREN declare_stmt SEMICOLON expr SEMICOLON assign_stmt RPAREN LBRACE stmt_list RBRACE
    {
        $$ = new ForStmt{
            std::unique_ptr<Stmt>($3), toBool($5),
            std::unique_ptr<Stmt>($7), std::unique_ptr<StmtList>($10)
        };
        $$->lineno = @1.first_line;
        $$->column = @1.first_column;
    }
    | FOR LPAREN assign_stmt SEMICOLON expr SEMICOLON assign_stmt RPAREN LBRACE stmt_list RBRACE
    {
        $$ = new ForStmt{
            std::unique_ptr<Stmt>($3), toBool($5),
            std::unique_ptr<Stmt>($7), std::unique_ptr<StmtList>($10)
        };
        $$->lineno = @1.first_line;
        $$->column = @1.first_column;
    }
    ;

/* 遍历容器、字符串或 channel: for x in list { ... } */
for_in_stmt:
    FOR IDENT IN expr LBRACE stmt_list RBRACE
    {
        $$ = at(@1, new ForInStmt(*$2, std::unique_ptr<Expr>($4), std::unique_ptr<StmtList>($6)));
        delete $2;
    }
    | FOR LPAREN expr COMMA expr RPAREN IN expr LBRACE stmt_list RBRACE
    {
        /* for (i, m) in simd<f32>.steps(n) { ... }：按向量宽度走完 [0, n)。
           两个名字按表达式解析（与 for (a, b = ...; ...) 共用开头），这里检查它们是名字 */
        auto* i = dynamic_cast<IdentExpr*>($3);
        auto* m = dynamic_cast<IdentExpr*>($5);
        auto* s = new ForInStmt(i ? i->ident : std::string("_"), std::unique_ptr<Expr>($8), std::unique_ptr<StmtList>($10));
        s->maskName = m ? m->ident : std::string("_");
        $$ = at(@1, s);
        if (!i || !m) {
            yyerror("for (i, m) in ... 的括号里需要两个名字");
        }
        delete $3;
        delete $5;
    }
    ;

select_case_list:
    select_case
    {
        $$ = new std::vector<std::unique_ptr<SelectCase>>();
        $$->push_back(std::unique_ptr<SelectCase>($1));
    }
    | select_case_list select_case
    {
        $$ = $1;
        $$->push_back(std::unique_ptr<SelectCase>($2));
    }
    ;

match_stmt:
    MATCH_KW expr LBRACE match_arm_list RBRACE
    {
        $$ = at(@1, new MatchStmt(std::unique_ptr<Expr>($2), std::move(*$4)));
        delete $4;
    }
    ;

match_arm_list:
    match_arm
    {
        $$ = new std::vector<MatchArm>();
        $$->push_back(std::move(*$1));
        delete $1;
    }
    | match_arm_list match_arm
    {
        $$ = $1;
        $$->push_back(std::move(*$2));
        delete $2;
    }
    ;

match_arm:
    CASE match_pattern_list LBRACE stmt_list RBRACE
    {
        $$ = new MatchArm{ false, std::move(*$2), std::unique_ptr<StmtList>($4), nullptr, @1.first_line, @1.first_column };
        delete $2;
    }
    | DEFAULT LBRACE stmt_list RBRACE
    {
        $$ = new MatchArm{ true, {}, std::unique_ptr<StmtList>($3), nullptr, @1.first_line, @1.first_column };
    }
    ;

match_pattern_list:
    match_pattern
    {
        $$ = new std::vector<MatchPattern>();
        $$->push_back(std::move(*$1));
        delete $1;
    }
    | match_pattern_list COMMA match_pattern
    {
        $$ = $1;
        $$->push_back(std::move(*$3));
        delete $3;
    }
    ;

match_pattern:
    expr
    {
        if (auto* call = dynamic_cast<FuncCallExpr*>($1)) {
            std::vector<std::string> bindings;
            bool allIdents = true;
            if (call->args) {
                for (const auto& a : call->args->args) {
                    if (auto* id = dynamic_cast<IdentExpr*>(a.get())) bindings.push_back(id->ident);
                    else { allIdents = false; break; }
                }
            }
            if (allIdents && !bindings.empty()) {
                $$ = new MatchPattern{ true, call->name->ident, std::move(bindings), nullptr, -1, @1.first_line, @1.first_column };
                delete $1;
            } else {
                $$ = new MatchPattern{ false, "", {}, std::unique_ptr<Expr>($1), -1, @1.first_line, @1.first_column };
            }
        } else {
            $$ = new MatchPattern{ false, "", {}, std::unique_ptr<Expr>($1), -1, @1.first_line, @1.first_column };
        }
    }
    ;

select_case:
    CASE IDENT ASSIGN expr LBRACE stmt_list RBRACE
    {
        /* case val = ch.recv() { ... } */
        auto* call = dynamic_cast<MethodCallExpr*>($4);
        if (!call || call->method->ident != "recv" || call->args) {
            reportErrorAt("语法分析", @4.first_line, @4.first_column, "select 的接收分支应写作 case v = ch.recv() { ... }");
            YYERROR;
        }
        $$ = new SelectCase();
        $$->kind = SelectCaseKind::Recv;
        $$->recvVarName = *$2;
        $$->channel = std::move(call->target);
        $$->body = std::unique_ptr<StmtList>($6);
        delete $2;
        delete $4;
    }
    | CASE IDENT ASSIGN expr COLON LBRACE stmt_list RBRACE
    {
        reportErrorSpan("语法分析", @5.first_line, @5.first_column, @5.last_line, @5.last_column,
                        "select 分支不再使用冒号，请去掉 ':'", "");
        auto* call = dynamic_cast<MethodCallExpr*>($4);
        $$ = new SelectCase();
        $$->kind = SelectCaseKind::Recv;
        $$->recvVarName = *$2;
        if (call) $$->channel = std::move(call->target);
        $$->body = std::unique_ptr<StmtList>($7);
        delete $2;
        delete $4;
    }
    | CASE expr LBRACE stmt_list RBRACE
    {
        /* case ch.send(expr) { ... }，或不绑定变量的接收 case ch.recv() { ... } */
        auto* call = dynamic_cast<MethodCallExpr*>($2);
        if (call && call->method->ident == "recv" && !call->args) {
            $$ = new SelectCase();
            $$->kind = SelectCaseKind::Recv;
            $$->channel = std::move(call->target);
            $$->body = std::unique_ptr<StmtList>($4);
            delete $2;
            break;
        }
        if (!call || call->method->ident != "send" || !call->args || call->args->args.size() != 1) {
            reportErrorAt("语法分析", @2.first_line, @2.first_column, "select 的分支应写作 case ch.send(x) { ... }、case v = ch.recv() { ... } 或 case ch.recv() { ... }");
            YYERROR;
        }
        $$ = new SelectCase();
        $$->kind = SelectCaseKind::Send;
        $$->channel = std::move(call->target);
        $$->sendValue = std::move(call->args->args[0]);
        $$->body = std::unique_ptr<StmtList>($4);
        delete $2;
    }
    | CASE expr COLON LBRACE stmt_list RBRACE
    {
        reportErrorSpan("语法分析", @3.first_line, @3.first_column, @3.last_line, @3.last_column,
                        "select 分支不再使用冒号，请去掉 ':'", "");
        auto* call = dynamic_cast<MethodCallExpr*>($2);
        $$ = new SelectCase();
        $$->kind = SelectCaseKind::Send;
        if (call && call->args && !call->args->args.empty()) {
            $$->channel = std::move(call->target);
            $$->sendValue = std::move(call->args->args[0]);
        }
        $$->body = std::unique_ptr<StmtList>($5);
        delete $2;
    }
    | DEFAULT LBRACE stmt_list RBRACE
    {
        /* default { ... } */
        $$ = new SelectCase();
        $$->kind = SelectCaseKind::Default;
        $$->body = std::unique_ptr<StmtList>($3);
    }
    | DEFAULT COLON LBRACE stmt_list RBRACE
    {
        reportErrorSpan("语法分析", @2.first_line, @2.first_column, @2.last_line, @2.last_column,
                        "select 的 default 分支不再使用冒号，请去掉 ':'", "");
        $$ = new SelectCase();
        $$->kind = SelectCaseKind::Default;
        $$->body = std::unique_ptr<StmtList>($4);
    }
    ;

arg_list:
    expr_list
    {
        $$ = new ArgList(std::move(*$1));
        delete $1;
    }
    ;

opt_args:
    %empty
    {
        $$ = nullptr;
    }
    | arg_list
    {
        $$ = $1;
    }
    ;

expr_list:
    expr
    {
        $$ = new ExprList();
        $$->push_back(std::unique_ptr<Expr>($1));
    }
    | expr_list COMMA expr
    {
        $$ = $1;
        $$->push_back(std::unique_ptr<Expr>($3));
    }
    ;

expr:
    NUMBER                      { $$ = at(@1, new NumberExpr($1)); }
    | FLOATNUMBER               { $$ = at(@1, new FloatNumberExpr($1)); }
    | NIL                       { $$ = at(@1, new NilExpr()); }
    | TRUE_KW                   { $$ = at(@1, new NumberExpr(1, 1)); }
    | FALSE_KW                  { $$ = at(@1, new NumberExpr(0, 1)); }
    | CHAR_LITERAL              { $$ = at(@1, new NumberExpr($1, 8)); }
    | STRING_LITERAL            { $$ = at(@1, new StringLiteralExpr(*$1)); delete $1; }
    | FSTR_BEGIN fstring_parts FSTR_END { $$ = at(@1, $2); }
    | LBRACKET RBRACKET         { $$ = at(@1, new ListExpr({})); }
    | LBRACKET expr_list opt_comma RBRACKET
    {
        $$ = at(@1, new ListExpr(std::move(*$2)));
        delete $2;
    }
    | IDENT                     { $$ = at(@1, new IdentExpr(*$1)); delete $1; }
    | THIS                      { $$ = at(@1, new IdentExpr("this", TypeInfo{ SymbolKind::Pointer, {}, 0, false })); }
    | LPAREN expr RPAREN        { $$ = $2; }

    /* 算术与位运算 */
    | expr PLUS expr            { $$ = binary(@2, '+', $1, $3); }
    | expr MINUS expr           { $$ = binary(@2, '-', $1, $3); }
    | expr STAR expr            { $$ = binary(@2, '*', $1, $3); }
    | expr DIVIDE expr          { $$ = binary(@2, '/', $1, $3); }
    | expr MOD expr             { $$ = binary(@2, '%', $1, $3); }
    | expr ANDSIGN expr         { $$ = binary(@2, '&', $1, $3); }
    | expr PIPE expr            { $$ = binary(@2, '|', $1, $3); }
    | expr CARET expr           { $$ = binary(@2, '^', $1, $3); }
    | expr SHL expr             { $$ = binary(@2, 'l', $1, $3); }
    | expr SHR expr             { $$ = binary(@2, 'r', $1, $3); }
    | PLUS expr %prec UNARY     { $$ = at(@1, new UnaryExpr('+', std::unique_ptr<Expr>($2))); }
    | MINUS expr %prec UNARY    { $$ = at(@1, new UnaryExpr('-', std::unique_ptr<Expr>($2))); }
    | TILDE expr                { $$ = at(@1, new UnaryExpr('~', std::unique_ptr<Expr>($2))); }

    /* 比较与逻辑运算，结果为 bool */
    | expr EQ expr              { $$ = compare(@2, "==", $1, $3); }
    | expr NEQ expr             { $$ = compare(@2, "!=", $1, $3); }
    | expr LT expr              { $$ = compare(@2, "<", $1, $3); }
    | expr LE expr              { $$ = compare(@2, "<=", $1, $3); }
    | expr GT expr              { $$ = compare(@2, ">", $1, $3); }
    | expr GE expr              { $$ = compare(@2, ">=", $1, $3); }
    | expr AND expr             { $$ = logical(@2, "&&", $1, $3); }
    | expr OR expr              { $$ = logical(@2, "||", $1, $3); }
    | NOT expr                  { $$ = at(@1, new BoolExpr("!", toBool($2))); }

    /* 指针 */
    | ANDSIGN expr %prec DEREF
    {
        reportErrorSpan("语法分析", @1.first_line, @1.first_column, @2.last_line, @2.last_column,
                        "取地址运算 & 已移除：对象本身就是引用，直接传递对象；需要修改外层变量时请返回新值", "");
        $$ = at(@1, new AddressOfExpr(std::unique_ptr<Expr>($2)));
    }
    | STAR expr %prec DEREF
    {
        reportErrorSpan("语法分析", @1.first_line, @1.first_column, @2.last_line, @2.last_column,
                        "解引用运算 * 已移除：对象引用直接用 . 访问字段", "");
        $$ = at(@1, new DereferenceExpr(std::unique_ptr<Expr>($2)));
    }

    /* 成员、下标与调用 */
    | expr DOT member_name %prec DOT
    {
        $$ = at(@2, new MemberAccessExpr(std::unique_ptr<Expr>($1),
                                         std::unique_ptr<IdentExpr>(at(@3, new IdentExpr(*$3)))));
        delete $3;
    }
    | expr LBRACKET expr_list RBRACKET
    {
        $$ = at(@3, new ArraySubscriptExpr(std::unique_ptr<Expr>($1), std::move(*$3)));
        delete $3;
    }
    | expr DOT GENERIC_IDENT LT type_list GT LPAREN opt_args RPAREN %prec DOT
    {
        /* 模块中的泛型函数：utils.max<i64>(a, b) */
        auto* call = new MethodCallExpr(std::unique_ptr<Expr>($1), std::unique_ptr<IdentExpr>(at(@3, new IdentExpr(*$3))),
                                        std::unique_ptr<ArgList>($8));
        call->typeArgs = std::move(*$5);
        $$ = at(@2, call);
        delete $3;
        delete $5;
    }
    | GENERIC_IDENT LT type_list GT LPAREN named_arg_list opt_comma RPAREN
    {
        /* 泛型 struct 的具名构造：Pair<int, string>(first: 1, second: "a") */
        auto* init = new StructInitExpr(nullptr, *$1, std::move(*$6));
        init->typeArgs = std::move(*$3);
        $$ = at(@$, init);
        delete $1;
        delete $3;
        delete $6;
    }
    | expr DOT GENERIC_IDENT LT type_list GT LPAREN named_arg_list opt_comma RPAREN %prec DOT
    {
        auto* init = new StructInitExpr(std::unique_ptr<Expr>($1), *$3, std::move(*$8));
        init->typeArgs = std::move(*$5);
        $$ = at(@$, init);
        delete $3;
        delete $5;
        delete $8;
    }
    | GENERIC_IDENT LT type_list GT LPAREN opt_args RPAREN
    {
        /* 显式给出类型实参的泛型函数调用：max<i64>(a, b) */
        auto* call = new FuncCallExpr(std::unique_ptr<IdentExpr>(at(@1, new IdentExpr(*$1))), std::unique_ptr<ArgList>($6));
        call->typeArgs = std::move(*$3);
        $$ = at(@1, call);
        delete $1;
        delete $3;
    }
    | expr LPAREN opt_args RPAREN
    {
        $$ = makeCallOf(@2, $1, $3);
    }
    | expr LPAREN opt_args RPAREN trailing_closure
    {
        $$ = makeCallOf(@2, $1, withTrailing($3, $5));
    }
    | expr LPAREN expr_list COMMA named_arg_list opt_comma RPAREN
    {
        /* 具名实参：f(a, size: 2) */
        $$ = makeCallOf(@2, $1, mixedArgs($3, $5));
    }
    | expr LPAREN expr_list COMMA named_arg_list opt_comma RPAREN trailing_closure
    {
        $$ = makeCallOf(@2, $1, withTrailing(mixedArgs($3, $5), $8));
    }
    | expr LPAREN named_arg_list opt_comma RPAREN trailing_closure
    {
        $$ = makeCallOf(@2, $1, withTrailing(mixedArgs(nullptr, $3), $6));
    }
    | expr LPAREN named_arg_list opt_comma RPAREN
    {
        if (auto* ident = dynamic_cast<IdentExpr*>($1)) {
            $$ = at(@$, new StructInitExpr(nullptr, ident->ident, std::move(*$3)));
            delete $1;
        } else if (auto* member = dynamic_cast<MemberAccessExpr*>($1)) {
            $$ = at(@$, new StructInitExpr(std::move(member->target), member->member->ident, std::move(*$3)));
            delete $1;
        } else {
            reportErrorAt("语法分析", @1.first_line, @1.first_column, "具名构造目标必须是结构体、联合体或枚举类型名");
            $$ = at(@$, new StructInitExpr(nullptr, "", std::move(*$3)));
            delete $1;
        }
        delete $3;
    }
    | SUPER LPAREN opt_args RPAREN
    {
        $$ = at(@1, new SuperCallExpr("", std::unique_ptr<ArgList>($3)));
    }
    | SUPER DOT member_name LPAREN opt_args RPAREN
    {
        $$ = at(@1, new SuperCallExpr(*$3, std::unique_ptr<ArgList>($5)));
        delete $3;
    }
    | TRY expr                  { $$ = at(@1, new TryExpr(std::unique_ptr<Expr>($2))); }
    | JOB_BLOCK LBRACE stmt_list RBRACE
    {
        /* job { ... }：只执行一次的任务，捕获规则和 spawn 相同 */
        $$ = at(@1, new JobExpr(std::unique_ptr<StmtList>($3)));
    }
    | ASYNC ARROW type_info LBRACE stmt_list RBRACE
    {
        /* async -> T { ... }：得到 task<T>，里面可以 await */
        $$ = asyncTask(@1, nullptr, $3, $5);
    }
    | ASYNC LPAREN named_arg_list opt_comma RPAREN ARROW type_info LBRACE stmt_list RBRACE
    {
        $$ = asyncTask(@1, mixedArgs(nullptr, $3), $7, $9);
    }
    | AWAIT expr %prec AWAIT    { $$ = at(@1, new AwaitExpr(std::unique_ptr<Expr>($2))); }
    | SPAWN ARROW type_info LBRACE stmt_list RBRACE
    {
        /* spawn -> T { ... }：在执行器上运行，得到 task<T> */
        $$ = spawnTask(@1, nullptr, $3, $5);
    }
    | SPAWN LPAREN named_arg_list opt_comma RPAREN ARROW type_info LBRACE stmt_list RBRACE
    {
        $$ = spawnTask(@1, mixedArgs(nullptr, $3), $7, $9);
    }
    | FUNC LPAREN opt_params RPAREN opt_return_type LBRACE stmt_list RBRACE
    {
        $$ = at(@1, new LambdaExpr(std::unique_ptr<ParamList>($3), std::unique_ptr<StmtList>($7), *$5));
        delete $5;
    }
    | NEW generic_name LT type_list GT LPAREN opt_args RPAREN
    {
        auto* expr = new NewExpr(std::make_unique<IdentExpr>(*$2), std::unique_ptr<ArgList>($7));
        expr->typeArgs = std::move(*$4);
        $$ = at(@1, expr);
        delete $2;
        delete $4;
    }
    | NEW dotted_name LPAREN opt_args RPAREN
    {
        $$ = at(@1, new NewExpr(std::make_unique<IdentExpr>(*$2), std::unique_ptr<ArgList>($4)));
        delete $2;
    }
    | NEW INTSIGN LBRACKET expr RBRACKET
    {
        reportErrorSpan("语法分析", @1.first_line, @1.first_column, @5.last_line, @5.last_column,
                        "new int[n] 已移除：请使用 vector", "vector<int>(n)");
        $$ = at(@1, new NewArrayExpr("int", false, std::unique_ptr<Expr>($4)));
    }
    | NEW FLOATSIGN LBRACKET expr RBRACKET
    {
        reportErrorSpan("语法分析", @1.first_line, @1.first_column, @5.last_line, @5.last_column,
                        "new float[n] 已移除：请使用 vector", "vector<float>(n)");
        $$ = at(@1, new NewArrayExpr("float", true, std::unique_ptr<Expr>($4)));
    }
    | scalar_type LPAREN expr RPAREN
    {
        $$ = at(@$, new CastExpr(*$1, std::unique_ptr<Expr>($3)));
        delete $1;
    }
    | STRINGSIGN LPAREN expr RPAREN
    {
        $$ = at(@$, new CastExpr(makeType(SymbolKind::String), std::unique_ptr<Expr>($3)));
    }
    | RAWPTR_KW LT type_info GT LPAREN expr RPAREN
    {
        std::unique_ptr<TypeInfo> ty(genericType(SymbolKind::RawPtr, $3));
        $$ = at(@$, new CastExpr(*ty, std::unique_ptr<Expr>($6)));
    }
    | SIMD_KW LT type_info COMMA NUMBER GT LPAREN opt_args RPAREN
    {
        /* simd<f32, 4>(a, b, c, d)：逐个给出每个通道 */
        std::unique_ptr<TypeInfo> ty(genericType(SymbolKind::Simd, $3));
        ty->lanes = static_cast<int>($5);
        $$ = at(@$, new SimdExpr(*ty, "", std::unique_ptr<ArgList>($8)));
    }
    | SIMD_KW LT type_info GT DOT IDENT LPAREN opt_args RPAREN
    {
        /* simd<f32>.splat(x)、.load(s, i)、.active(i, n)、.lanes()：可伸缩向量，通道数运行时才知道 */
        std::unique_ptr<TypeInfo> ty(genericType(SymbolKind::Simd, $3));
        ty->lanes = -1; /* 语义分析按元素的位宽换成 -(128 / 位宽) */
        $$ = at(@$, new SimdExpr(*ty, *$6, std::unique_ptr<ArgList>($8)));
        delete $6;
    }
    | SIMD_KW LT type_info COMMA NUMBER GT DOT IDENT LPAREN opt_args RPAREN
    {
        /* simd<f32, 4>.splat(x)、.load(s, i)、.from(v) */
        std::unique_ptr<TypeInfo> ty(genericType(SymbolKind::Simd, $3));
        ty->lanes = static_cast<int>($5);
        $$ = at(@$, new SimdExpr(*ty, *$8, std::unique_ptr<ArgList>($10)));
        delete $8;
    }
    | VECTOR LT type_info GT LPAREN opt_args RPAREN
    {
        std::unique_ptr<TypeInfo> ty(genericType(SymbolKind::Vector, $3));
        $$ = at(@$, new ContainerInitExpr(*ty, std::unique_ptr<ArgList>($6)));
    }
    | DEQUE LT type_info GT LPAREN opt_args RPAREN
    {
        std::unique_ptr<TypeInfo> ty(genericType(SymbolKind::Deque, $3));
        $$ = at(@$, new ContainerInitExpr(*ty, std::unique_ptr<ArgList>($6)));
    }
    | QUEUE LT type_info GT LPAREN opt_args RPAREN
    {
        std::unique_ptr<TypeInfo> ty(genericType(SymbolKind::Queue, $3));
        $$ = at(@$, new ContainerInitExpr(*ty, std::unique_ptr<ArgList>($6)));
    }
    | MAP LT type_info COMMA type_info GT LPAREN opt_args RPAREN
    {
        std::unique_ptr<TypeInfo> ty(genericType(SymbolKind::Map, $3, $5));
        $$ = at(@$, new ContainerInitExpr(*ty, std::unique_ptr<ArgList>($8)));
    }
    | CHANNEL LT type_info GT LPAREN opt_args RPAREN
    {
        std::unique_ptr<TypeInfo> ty(genericType(SymbolKind::Channel, $3));
        $$ = at(@$, new ContainerInitExpr(*ty, std::unique_ptr<ArgList>($6)));
    }

    /* 内建函数 */
    | SIZEOF_KW LPAREN type_info RPAREN
    {
        $$ = at(@$, new LayoutQueryExpr(LayoutQueryExpr::Kind::SizeOf, *$3));
        delete $3;
    }
    | ALIGNOF_KW LPAREN type_info RPAREN
    {
        $$ = at(@$, new LayoutQueryExpr(LayoutQueryExpr::Kind::AlignOf, *$3));
        delete $3;
    }
    | OFFSETOF_KW LPAREN type_info COMMA IDENT RPAREN
    {
        $$ = at(@$, new LayoutQueryExpr(LayoutQueryExpr::Kind::OffsetOf, *$3, *$5));
        delete $3;
        delete $5;
    }
    | TYPENAME_KW LPAREN expr RPAREN  { $$ = at(@1, new TypenameExpr(std::unique_ptr<Expr>($3))); }
    | FIELDCOUNT LPAREN expr RPAREN   { $$ = at(@1, new FieldCountExpr(std::unique_ptr<Expr>($3))); }
    | METHODCOUNT LPAREN expr RPAREN  { $$ = at(@1, new MethodCountExpr(std::unique_ptr<Expr>($3))); }
    | FIELDNAME LPAREN expr COMMA expr RPAREN
    {
        $$ = at(@1, new FieldNameExpr(std::unique_ptr<Expr>($3), std::unique_ptr<Expr>($5)));
    }
    | METHODNAME LPAREN expr COMMA expr RPAREN
    {
        $$ = at(@1, new MethodNameExpr(std::unique_ptr<Expr>($3), std::unique_ptr<Expr>($5)));
    }
    | INVOKE LPAREN expr COMMA expr RPAREN
    {
        $$ = at(@1, new InvokeExpr(std::unique_ptr<Expr>($3), std::unique_ptr<Expr>($5), nullptr));
    }
    | INVOKE LPAREN expr COMMA expr COMMA arg_list RPAREN
    {
        $$ = at(@1, new InvokeExpr(std::unique_ptr<Expr>($3), std::unique_ptr<Expr>($5), std::unique_ptr<ArgList>($7)));
    }
    ;

fstring_parts:
    %empty
    {
        $$ = new FormatExpr();
    }
    | fstring_parts FSTR_TEXT
    {
        $$ = $1;
        $$->addText(*$2);
        delete $2;
    }
    | fstring_parts FSTR_OPEN expr FSTR_CLOSE
    {
        $$ = $1;
        $$->addValue(std::unique_ptr<Expr>($3), "");
    }
    | fstring_parts FSTR_OPEN expr FSTR_SPEC
    {
        $$ = $1;
        $$->addValue(std::unique_ptr<Expr>($3), *$4);
        delete $4;
    }
    ;

opt_comma: %empty | COMMA ;

trailing_closure:
    FUNC LPAREN opt_params RPAREN opt_return_type LBRACE stmt_list RBRACE
    {
        $$ = at(@1, new LambdaExpr(std::unique_ptr<ParamList>($3), std::unique_ptr<StmtList>($7), *$5));
        delete $5;
    }
    ;

named_arg:
    member_name COLON expr
    {
        $$ = new std::pair<std::string, std::unique_ptr<Expr>>(*$1, std::unique_ptr<Expr>($3));
        delete $1;
    }
    ;

named_arg_list:
    named_arg
    {
        $$ = new std::vector<std::pair<std::string, std::unique_ptr<Expr>>>();
        $$->push_back(std::move(*$1));
        delete $1;
    }
    | named_arg_list COMMA named_arg
    {
        $$ = $1;
        $$->push_back(std::move(*$3));
        delete $3;
    }
    ;

dim_list:
    NUMBER
    {
        $$ = new std::vector<int>();
        $$->push_back($1);
    }
    | dim_list COMMA NUMBER
    {
        $$ = $1;
        $$->push_back($3);
    }
    ;

type_info:
    base_type
    {
        $$ = $1;
    }
    |
    LBRACKET dim_list RBRACKET
    {
        std::string dimsStr = "[";
        for (size_t i = 0; i < $2->size(); ++i) dimsStr += (i ? ", " : "") + std::to_string((*$2)[i]);
        dimsStr += "]";
        reportErrorSpan("语法分析", @$.first_line, @$.first_column, @$.last_line, @$.last_column,
                        "数组类型需要写明元素类型，请写作 " + dimsStr + "int", dimsStr + "int");
        $$ = new TypeInfo{ SymbolKind::Array, *$2, 0, false };
        $$->typeParams.push_back(makeType(SymbolKind::Int, 32, false));
        delete $2;
    }
    |
    LBRACKET dim_list RBRACKET type_info
    {
        $$ = new TypeInfo{ SymbolKind::Array, *$2, 0, $4->isFloat };
        $$->intBits = $4->intBits;
        $$->isUnsigned = $4->isUnsigned;
        $$->floatBits = $4->floatBits;
        $$->typeParams.push_back(*$4);
        delete $2;
        delete $4;
    }
    | STAR type_info %prec DEREF
    {
        /* 类类型本身就是引用；保留原类型以便继续分析 */
        $$ = $2;
        if ($$->kind == SymbolKind::Class) {
            reportErrorSpan("语法分析", @1.first_line, @1.first_column, @2.last_line, @2.last_column,
                            "指针类型 *" + $$->className + " 已移除：类类型本身就是引用", $$->className);
        } else {
            reportErrorSpan("语法分析", @1.first_line, @1.first_column, @2.last_line, @2.last_column,
                            "指针类型已移除：数值请直接传值或使用 vector，对象使用类类型", "");
        }
    }
    | WEAK type_info %prec DEREF
    {
        if ($2->kind != SymbolKind::Class || $2->className.starts_with("(")) {
            reportErrorSpan("语法分析", @1.first_line, @1.first_column, @2.last_line, @2.last_column,
                            "weak 只能用于类与函数类型", "");
        }
        $$ = genericType(SymbolKind::Weak, $2);
    }
    ;

qualified_type:
    type_info
    {
        $$ = $1;
    }
    | CONST_KW type_info
    {
        $$ = $2;
        $$->isConst = true;
    }
    | type_info CONST_KW
    {
        $$ = $1;
        $$->isConst = true;
    }
    | READONLY_KW type_info
    {
        $$ = $2;
        $$->isReadonly = true;
    }
    | type_info READONLY_KW
    {
        $$ = $1;
        $$->isReadonly = true;
    }
    ;

type_list:
    type_info
    {
        $$ = new std::vector<TypeInfo>{ *$1 };
        delete $1;
    }
    | type_list COMMA type_info
    {
        $$ = $1;
        $$->push_back(*$3);
        delete $3;
    }
    ;

opt_type_list:
    %empty
    {
        $$ = new std::vector<TypeInfo>();
    }
    | type_list
    {
        $$ = $1;
    }
    ;

scalar_type:
    INTSIGN       { $$ = new TypeInfo(makeType(SymbolKind::Int, 32, false)); }
    | I8SIGN      { $$ = new TypeInfo(makeType(SymbolKind::Int, 8, false)); }
    | I16SIGN     { $$ = new TypeInfo(makeType(SymbolKind::Int, 16, false)); }
    | I32SIGN     { $$ = new TypeInfo(makeType(SymbolKind::Int, 32, false)); }
    | I64SIGN     { $$ = new TypeInfo(makeType(SymbolKind::Int, 64, false)); }
    | ISIZESIGN   { $$ = new TypeInfo(makeType(SymbolKind::Int, 64, false)); }
    | U8SIGN      { $$ = new TypeInfo(makeType(SymbolKind::Int, 8, true)); }
    | U16SIGN     { $$ = new TypeInfo(makeType(SymbolKind::Int, 16, true)); }
    | U32SIGN     { $$ = new TypeInfo(makeType(SymbolKind::Int, 32, true)); }
    | U64SIGN     { $$ = new TypeInfo(makeType(SymbolKind::Int, 64, true)); }
    | USIZESIGN   { $$ = new TypeInfo(makeType(SymbolKind::Int, 64, true)); }
    | BOOLSIGN    { $$ = new TypeInfo(makeType(SymbolKind::Int, 1, true)); }
    | BYTESIGN    { $$ = new TypeInfo(makeType(SymbolKind::Int, 8, true)); }
    | FLOATSIGN   { $$ = new TypeInfo(makeType(SymbolKind::Float, 32, false, 32)); }
    | F32SIGN     { $$ = new TypeInfo(makeType(SymbolKind::Float, 32, false, 32)); }
    | F64SIGN     { $$ = new TypeInfo(makeType(SymbolKind::Float, 32, false, 64)); }
    ;

base_type:
    scalar_type   { $$ = $1; }
    | VOIDSIGN    { $$ = new TypeInfo(makeType(SymbolKind::Invalid)); $$->isVoid = true; }
    | STRINGSIGN  { $$ = new TypeInfo(makeType(SymbolKind::String)); }
    | generic_name LT type_list GT
    {
        /* 泛型类型的实例：Box<int>；语义分析时实例化 */
        $$ = new TypeInfo{ SymbolKind::Class, {}, 1, false, *$1 };
        $$->typeParams = std::move(*$3);
        delete $1;
        delete $3;
    }
    | dotted_name
    {
        /* 类类型的值是对象引用，可以为 nil */
        $$ = new TypeInfo{ SymbolKind::Class, {}, 1, false, *$1 };
        delete $1;
    }
    | EXTERN STRING_LITERAL FUNC LPAREN opt_type_list RPAREN opt_return_type
    {
        /* C 函数指针：extern "C" func(T...) -> R */
        if (*$2 != "C") reportErrorAt("语法分析", @2.first_line, @2.first_column, "只支持 extern \"C\" func(...) 函数指针类型");
        $$ = new TypeInfo(makeCFuncType(*$7, *$5));
        delete $2;
        delete $5;
        delete $7;
    }
    | FUNC LPAREN opt_type_list RPAREN opt_return_type
    {
        $$ = new TypeInfo(makeFuncType(*$5, *$3));
        delete $3;
        delete $5;
    }
    | VECTOR LT type_info GT                 { $$ = genericType(SymbolKind::Vector, $3); }
    | SPAN_KW LT qualified_type GT           { $$ = genericType(SymbolKind::Span, $3); }
    | RAWPTR_KW LT type_info GT              { $$ = genericType(SymbolKind::RawPtr, $3); }
    | MAP LT type_info COMMA type_info GT    { $$ = genericType(SymbolKind::Map, $3, $5); }
    | DEQUE LT type_info GT                  { $$ = genericType(SymbolKind::Deque, $3); }
    | QUEUE LT type_info GT                  { $$ = genericType(SymbolKind::Queue, $3); }
    | CHANNEL LT type_info GT                { $$ = genericType(SymbolKind::Channel, $3); }
    | SYNC_KW LT type_info GT
    {
        $$ = genericType(SymbolKind::Sync, $3);
        $$->className = *$1;
        if (*$1 != "atomic" && *$1 != "mutex" && *$1 != "rwlock") {
            reportErrorSpan("语法分析", @1.first_line, @1.first_column, @4.last_line, @4.last_column, *$1 + " 不带类型参数", *$1);
        }
        delete $1;
    }
    | CHANNEL LT type_info COMMA NUMBER GT
    {
        $$ = genericType(SymbolKind::Channel, $3);
        $$->channelCapacity = $5;
    }
    | SIMD_KW LT type_info COMMA NUMBER GT
    {
        $$ = genericType(SymbolKind::Simd, $3);
        $$->lanes = static_cast<int>($5);
    }
    | SIMD_KW LT type_info GT
    {
        $$ = genericType(SymbolKind::Simd, $3);
        $$->lanes = -1;
    }
    ;

%%

static std::string translateTokenName(const std::string& raw)
{
    static const std::unordered_map<std::string, std::string> names{
        {"SEMICOLON", "';'"}, {"COMMA", "','"}, {"COLON", "':'"}, {"DOT", "'.'"},
        {"LPAREN", "'('"}, {"RPAREN", "')'"}, {"LBRACE", "'{'"}, {"RBRACE", "'}'"},
        {"LBRACKET", "'['"}, {"RBRACKET", "']'"}, {"ARROW", "'->'"}, {"ASSIGN", "'='"},
        {"IDENT", "标识符"}, {"NUMBER", "整数字面量"}, {"FLOATNUMBER", "浮点数字面量"},
        {"STRING_LITERAL", "字符串字面量"}, {"CHAR_LITERAL", "字符字面量"},
        {"$end", "文件末尾"}, {"FUNC", "'func'"}, {"LET", "'let'"}, {"CLASS", "'class'"},
        {"RETURN", "'return'"}, {"IF", "'if'"}, {"ELSE", "'else'"}, {"WHILE", "'while'"},
        {"FOR", "'for'"}, {"IMPORT", "'import'"}, {"LT", "'<'"}, {"GT", "'>'"},
    };
    auto it = names.find(raw);
    return it != names.end() ? it->second : raw;
}

static std::string formatBisonError(const std::string& s, std::string& outFixIt)
{
    const std::string prefix = "syntax error, unexpected ";
    if (s.rfind(prefix, 0) != 0) return s;
    std::string rest = s.substr(prefix.size());
    size_t expPos = rest.find(", expecting ");
    if (expPos == std::string::npos) {
        return "意外的 " + translateTokenName(rest);
    }
    std::string unexp = translateTokenName(rest.substr(0, expPos));
    std::string expPart = rest.substr(expPos + 12);
    std::string translatedExp;
    size_t start = 0;
    while (start < expPart.size()) {
        size_t orPos = expPart.find(" or ", start);
        std::string item = (orPos == std::string::npos) ? expPart.substr(start) : expPart.substr(start, orPos - start);
        if (!translatedExp.empty()) translatedExp += " 或 ";
        translatedExp += translateTokenName(item);
        if (item == "SEMICOLON" && expPart.find(" or ") == std::string::npos) {
            outFixIt = ";";
        }
        if (orPos == std::string::npos) break;
        start = orPos + 4;
    }
    return "期望 " + translatedExp + "，但遇到 " + unexp;
}

void yyerror(const char* s)
{
    const std::string token = yytext ? yytext : "";
    if (lexerDepth() == 0 && (token == "program" || token == "main")) {
        reportErrorSpan("语法分析", yylloc.first_line, yylloc.first_column, yylloc.last_line, yylloc.last_column,
                        "程序入口写作 func main() { ... }，不再需要 program 与 main 块");
        return;
    }
    std::string fixit;
    const std::string raw = s ? s : "syntax error";
    // 遇到的是关键字（记号名不是 IDENT，而原文是一个单词）：直接说明它是关键字
    const std::string prefix = "syntax error, unexpected ";
    const std::string unexpected = raw.rfind(prefix, 0) == 0 ? raw.substr(prefix.size(), raw.find(',', prefix.size()) - prefix.size()) : "";
    const bool isWord = !token.empty() && std::all_of(token.begin(), token.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; })
                        && std::isalpha(static_cast<unsigned char>(token[0]));
    if (isWord && !unexpected.empty() && unexpected != "IDENT" && unexpected != "GENERIC_IDENT" && unexpected != "NUMBER"
        && unexpected != "FLOATNUMBER"
        && (raw.find("IDENT") != std::string::npos
            || (raw.ends_with("expecting RPAREN") && (unexpected.ends_with("SIGN") || unexpected.ends_with("_KW"))))) {
        reportErrorSpan("语法分析", yylloc.first_line, yylloc.first_column, yylloc.last_line, yylloc.last_column,
                        "'" + token + "' 是关键字，不能用作变量、参数、函数或类型的名字（方法名和字段名可以用）");
        return;
    }
    if (unexpected == "IF" && raw.find("expecting AT_IF") != std::string::npos) {
        reportErrorSpan("语法分析", yylloc.first_line, yylloc.first_column, yylloc.last_line, yylloc.last_column,
                        "条件编译的后续分支写作 else @if (...) { ... }", "@if");
        return;
    }
    std::string msg = formatBisonError(raw, fixit);
    if (!token.empty() && token != "\n") {
        msg += "（在 '" + token + "' 附近）";
    }
    reportErrorSpan("语法分析", yylloc.first_line, yylloc.first_column,
                    yylloc.last_line, yylloc.last_column, msg, fixit);
}
