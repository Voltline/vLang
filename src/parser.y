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
void yyerror(const char* s)
{
    std::string msg = std::string{s} + " (near '" + yytext + "')";
    reportErrorAt("语法分析", yylineno, yycolumn, msg);
}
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
    std::unique_ptr<StmtList> main_body;
};
extern Program* rootProgram;

using ExprList = std::vector<std::unique_ptr<Expr>>;

// 记录节点在源码中的位置
template <typename Node, typename Location>
static Node* at(const Location& loc, Node* node)
{
    node->lineno = loc.first_line;
    node->column = loc.first_column;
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

static TypeInfo makeType(SymbolKind kind, int intBits = 32)
{
    TypeInfo type{ kind, {}, 0, kind == SymbolKind::Float };
    type.intBits = intBits;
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

// error("...") 创建内建的 error 对象，其余为函数调用
template <typename Location>
static Expr* makeCall(const Location& loc, std::string* name, ArgList* args)
{
    std::unique_ptr<ArgList> arguments(args);
    auto ident = std::unique_ptr<IdentExpr>(at(loc, new IdentExpr(*name)));
    delete name;
    if (ident->ident == "error") return at(loc, new NewExpr(std::move(ident), std::move(arguments)));
    return at(loc, new FuncCallExpr(std::move(ident), std::move(arguments)));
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
    ArgList* argList; // 函数调用与output共用
    std::vector<int>* dims; // 数组维度信息
    TypeInfo* typeInfo;  // 类型信息
    Func* nestedFuncStmt; // 嵌套函数定义语句
    std::vector<std::unique_ptr<Expr>>* exprList;
    std::vector<TypeInfo>* typeList;
    SelectCase* selectCase;
    std::vector<std::unique_ptr<SelectCase>>* selectCaseList;
}

%debug

%type <program> input

%type <func> func
%type <externFunc> extern_func_decl
%type <topLevel> top_level_list top_level_item
%type <typeInfo> opt_return_type
%type <classDecl> class_def
%type <classMembers> class_member_list class_member
%type <fieldDecl> field_decl
%type <methodDecl> method_decl
%type <ctorDecl> ctor_decl
%type <dtorDecl> dtor_decl
%type <enumDecl> enum_def
%type <enumValues> enum_value_list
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
%type <stmt> for_range_channel_stmt
%type <nestedFuncStmt> nested_func_stmt
%type <selectCase> select_case
%type <selectCaseList> select_case_list

%type <expr> expr
%type <exprList> expr_list
%type <enumValues> name_list
%type <ident> dotted_name compound_assign

%type <dims> dim_list
%type <typeInfo> type_info
%type <typeInfo> base_type
%type <typeList> type_list opt_type_list

%token <num> NUMBER
%token <fnum> FLOATNUMBER
%token <strval> STRING_LITERAL
%token <ident> IDENT

%token PROGRAM FUNC EXTERN MAIN LET IF ELSE WHILE FOR INPUT OUTPUT RETURN NIL INTSIGN I64SIGN BOOLSIGN BYTESIGN VOIDSIGN FLOATSIGN STRINGSIGN STRLEN READLN ITOS CLASS EXTENDS THIS NEW DELETE BREAK CONTINUE TRUE_KW FALSE_KW ENUM IMPORT SELECT CASE DEFAULT
%token TYPENAME_KW FIELDCOUNT METHODCOUNT FIELDNAME METHODNAME INVOKE
%token VECTOR MAP DEQUE QUEUE CHANNEL SPAWN IN
%token PRINTF SCANF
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
%right UNARY TILDE TRY
%left DOT
%right DEREF
%left LPAREN LBRACKET

%%
input:
    PROGRAM IDENT LBRACE top_level_list RBRACE
    {
        const bool hasMain = static_cast<bool>($4->main_body);
        auto mainBody = $4->main_body ? std::move($4->main_body)
                                      : std::make_unique<StmtList>(std::vector<std::unique_ptr<Stmt>>());
        $$ = new Program(std::make_unique<IdentExpr>(*$2),
                         std::move($4->imports),
                         std::move($4->classes),
                         std::move($4->enums),
                         std::move($4->functions),
                         std::move(mainBody),
                         std::move($4->externFuncs));
        rootProgram = $$;
        $$->hasMain = hasMain;
        $$->lineno = @1.first_line;
        $$->column = @1.first_column;
        delete $2;
        delete $4;
    }
    | top_level_list
    {
        const bool hasMain = static_cast<bool>($1->main_body);
        auto mainBody = $1->main_body ? std::move($1->main_body)
                                      : std::make_unique<StmtList>(std::vector<std::unique_ptr<Stmt>>());
        $$ = new Program(std::make_unique<IdentExpr>("vLangProgram"),
                         std::move($1->imports),
                         std::move($1->classes),
                         std::move($1->enums),
                         std::move($1->functions),
                         std::move(mainBody),
                         std::move($1->externFuncs));
        rootProgram = $$;
        $$->hasMain = hasMain;
        $$->lineno = @1.first_line;
        $$->column = @1.first_column;
        delete $1;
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
        if ($2->main_body) {
            $$->main_body = std::move($2->main_body);
        }
        delete $2;
    }
    ;

top_level_item
    : IMPORT dotted_name SEMICOLON
    {
        $$ = new TopLevelAggregate();
        $$->imports.push_back({ *$2, @2.first_line, @2.first_column });
        delete $2;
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
    | extern_func_decl
    {
        $$ = new TopLevelAggregate();
        $$->externFuncs.push_back(std::unique_ptr<ExternFuncDecl>($1));
    }
    | func
    {
        $$ = new TopLevelAggregate();
        $$->functions.push_back(std::unique_ptr<Func>($1));
    }
    | MAIN LBRACE stmt_list RBRACE
    {
        $$ = new TopLevelAggregate();
        $$->main_body = std::unique_ptr<StmtList>($3);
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
    : EXTERN FUNC IDENT LPAREN param_list RPAREN opt_return_type SEMICOLON
    {
        $$ = new ExternFuncDecl(std::make_unique<IdentExpr>(*$3), std::unique_ptr<ParamList>($5), *$7);
        $$->lineno = @1.first_line;
        $$->column = @1.first_column;
        delete $3;
        delete $7;
    }
    | EXTERN FUNC IDENT LPAREN RPAREN opt_return_type SEMICOLON
    {
        $$ = new ExternFuncDecl(std::make_unique<IdentExpr>(*$3), nullptr, *$6);
        $$->lineno = @1.first_line;
        $$->column = @1.first_column;
        delete $3;
        delete $6;
    }
    ;

enum_def
    : ENUM IDENT LBRACE enum_value_list RBRACE
    {
        $$ = new EnumDecl(*$2, std::move(*$4));
        $$->lineno = @1.first_line;
        $$->column = @1.first_column;
        delete $2;
        delete $4;
    }
    ;

enum_value_list
    : IDENT
    {
        $$ = new std::vector<std::string>();
        $$->push_back(*$1);
        delete $1;
    }
    | enum_value_list COMMA IDENT
    {
        $$ = $1;
        $$->push_back(*$3);
        delete $3;
    }
    ;

class_def:
    CLASS IDENT LBRACE class_member_list RBRACE
    {
        $$ = at(@1, new ClassDecl(std::make_unique<IdentExpr>(*$2), nullptr, std::move($4->fields), std::move($4->methods), std::move($4->ctors), std::move($4->dtor)));
        delete $2;
        delete $4;
    }
    | CLASS IDENT EXTENDS dotted_name LBRACE class_member_list RBRACE
    {
        $$ = at(@1, new ClassDecl(std::make_unique<IdentExpr>(*$2), std::unique_ptr<IdentExpr>(at(@4, new IdentExpr(*$4))), std::move($6->fields), std::move($6->methods), std::move($6->ctors), std::move($6->dtor)));
        delete $2;
        delete $4;
        delete $6;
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
    ;

field_decl
    : LET IDENT COLON type_info
    {
        $$ = new FieldDecl(std::make_unique<IdentExpr>(*$2, *$4), *$4);
        $$->lineno = @1.first_line;
        $$->column = @1.first_column;
        delete $2;
        delete $4;
    }
    ;

method_decl
    : FUNC IDENT LPAREN opt_params RPAREN opt_return_type LBRACE stmt_list RBRACE
    {
        $$ = at(@1, new MethodDecl(std::make_unique<IdentExpr>(*$2), std::unique_ptr<ParamList>($4), std::unique_ptr<StmtList>($8), nullptr, *$6));
        delete $2;
        delete $6;
    }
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
    | FUNC MAIN LPAREN RPAREN opt_return_type LBRACE stmt_list RBRACE
    {
        $$ = at(@1, new Func(std::make_unique<IdentExpr>("main"), nullptr, std::unique_ptr<StmtList>($7), nullptr, *$5));
        delete $5;
    }
    ;

nested_func_stmt:
    FUNC IDENT LPAREN opt_params RPAREN opt_return_type LBRACE stmt_list RBRACE
    {
        $$ = at(@1, new Func(std::make_unique<IdentExpr>(*$2), std::unique_ptr<ParamList>($4), std::unique_ptr<StmtList>($8), nullptr, *$6));
        delete $2;
        delete $6;
    }
    ;

opt_return_type:
    /* empty */
    {
        $$ = new TypeInfo{ SymbolKind::Int, {} };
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
    /* empty */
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
        $$->params.push_back(std::make_unique<IdentExpr>(*$1, TypeInfo{ SymbolKind::Int, {} }));
        delete $1;
    }
    | IDENT COLON type_info
    {
        $$ = new ParamList(std::vector<std::unique_ptr<IdentExpr>>());
        $$->params.push_back(std::make_unique<IdentExpr>(*$1, *$3));
        delete $1;
        delete $3;
    }
    | param_list COMMA IDENT
    {
        $$ = $1;
        $$->params.push_back(std::make_unique<IdentExpr>(*$3, TypeInfo{ SymbolKind::Int, {} }));
        delete $3;
    }
    | param_list COMMA IDENT COLON type_info
    {
        $$ = $1;
        $$->params.push_back(std::make_unique<IdentExpr>(*$3, *$5));
        delete $3;
        delete $5;
    }
    ;

block_stmt:
    if_stmt | while_stmt | for_stmt | for_range_channel_stmt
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
    | DEFER LBRACE stmt_list RBRACE
    {
        $$ = at(@1, new DeferStmt(std::unique_ptr<StmtList>($3)));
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
            || dynamic_cast<InvokeExpr*>($1) || dynamic_cast<NewExpr*>($1) || dynamic_cast<ReadlnExpr*>($1);
        if (!isCall) {
            reportErrorAt("语法分析", @1.first_line, @1.first_column, "表达式的结果没有被使用，不能单独作为语句");
        }
        $$ = new ExprStmt(std::unique_ptr<Expr>($1));
        $$->lineno = $1->lineno;
        $$->column = $1->column;
    }
    | INPUT LPAREN expr_list RPAREN
    {
        $$ = at(@1, new InputStmt(std::move(*$3)));
        delete $3;
    }
    | OUTPUT LPAREN arg_list RPAREN
    {
        $$ = at(@1, new OutputStmt{ std::unique_ptr<ArgList>($3) });
    }
    | PRINTF LPAREN arg_list RPAREN
    {
        $$ = at(@1, new PrintfStmt{ std::unique_ptr<ArgList>($3) });
    }
    | SCANF LPAREN arg_list RPAREN
    {
        $$ = at(@1, new ScanfStmt{ std::unique_ptr<ArgList>($3) });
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
        $$ = at(@1, new DeleteStmt(std::unique_ptr<Expr>($2)));
    }
    | DEFER simple_stmt
    {
        std::vector<std::unique_ptr<Stmt>> body;
        body.push_back(std::unique_ptr<Stmt>($2));
        $$ = at(@1, new DeferStmt(std::make_unique<StmtList>(std::move(body))));
    }
    ;

stmt_list:
    /* empty */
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
    | LET IDENT COLON type_info
    {
        $$ = at(@1, new DeclareStmt(std::make_unique<IdentExpr>(*$2, *$4), nullptr));
        delete $2;
        delete $4;
    }
    | LET IDENT COLON type_info ASSIGN expr
    {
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

/* range-for channel: for val in ch { ... } */
for_range_channel_stmt:
    FOR IDENT IN expr LBRACE stmt_list RBRACE
    {
        $$ = new ForRangeChannelStmt(*$2, std::unique_ptr<Expr>($4),
                                     std::unique_ptr<StmtList>($6));
        $$->lineno = @1.first_line;
        $$->column = @1.first_column;
        delete $2;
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

select_case:
    CASE IDENT ASSIGN expr COLON LBRACE stmt_list RBRACE
    {
        /* case val = ch.recv(): { ... } */
        auto* call = dynamic_cast<MethodCallExpr*>($4);
        if (!call || call->method->ident != "recv" || call->args) {
            reportErrorAt("语法分析", @4.first_line, @4.first_column, "select 的接收分支应写作 case v = ch.recv(): { ... }");
            YYERROR;
        }
        $$ = new SelectCase();
        $$->kind = SelectCaseKind::Recv;
        $$->recvVarName = *$2;
        $$->channel = std::move(call->target);
        $$->body = std::unique_ptr<StmtList>($7);
        delete $2;
        delete $4;
    }
    | CASE expr COLON LBRACE stmt_list RBRACE
    {
        /* case ch.send(expr): { ... } */
        auto* call = dynamic_cast<MethodCallExpr*>($2);
        if (!call || call->method->ident != "send" || !call->args || call->args->args.size() != 1) {
            reportErrorAt("语法分析", @2.first_line, @2.first_column, "select 的发送分支应写作 case ch.send(x): { ... }");
            YYERROR;
        }
        $$ = new SelectCase();
        $$->kind = SelectCaseKind::Send;
        $$->channel = std::move(call->target);
        $$->sendValue = std::move(call->args->args[0]);
        $$->body = std::unique_ptr<StmtList>($5);
        delete $2;
    }
    | DEFAULT COLON LBRACE stmt_list RBRACE
    {
        /* default: { ... } */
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
    /* empty */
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
    | TRUE_KW                   { $$ = at(@1, new NumberExpr(1)); }
    | FALSE_KW                  { $$ = at(@1, new NumberExpr(0)); }
    | STRING_LITERAL            { $$ = at(@1, new StringLiteralExpr(*$1)); delete $1; }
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
    | ANDSIGN expr %prec DEREF  { $$ = at(@1, new AddressOfExpr(std::unique_ptr<Expr>($2))); }
    | STAR expr %prec DEREF     { $$ = at(@1, new DereferenceExpr(std::unique_ptr<Expr>($2))); }

    /* 成员、下标与调用 */
    | expr DOT IDENT %prec DOT
    {
        $$ = at(@2, new MemberAccessExpr(std::unique_ptr<Expr>($1), std::make_unique<IdentExpr>(*$3)));
        delete $3;
    }
    | expr LBRACKET expr_list RBRACKET
    {
        $$ = at(@3, new ArraySubscriptExpr(std::unique_ptr<Expr>($1), std::move(*$3)));
        delete $3;
    }
    | expr LPAREN opt_args RPAREN
    {
        std::unique_ptr<ArgList> args($3);
        if (auto* ident = dynamic_cast<IdentExpr*>($1); ident && ident->ident != "this") {
            $$ = makeCall(@2, new std::string(ident->ident), args.release());
            delete $1;
        } else if (auto* member = dynamic_cast<MemberAccessExpr*>($1)) {
            $$ = new MethodCallExpr(std::move(member->target), std::move(member->member), std::move(args));
            $$->lineno = member->lineno;
            $$->column = member->column;
            delete $1;
        } else {
            $$ = at(@2, new ValueCallExpr(std::unique_ptr<Expr>($1), std::move(args)));
        }
    }
    | SUPER LPAREN opt_args RPAREN
    {
        $$ = at(@1, new SuperCallExpr("", std::unique_ptr<ArgList>($3)));
    }
    | SUPER DOT IDENT LPAREN opt_args RPAREN
    {
        $$ = at(@1, new SuperCallExpr(*$3, std::unique_ptr<ArgList>($5)));
        delete $3;
    }
    | TRY expr                  { $$ = at(@1, new TryExpr(std::unique_ptr<Expr>($2))); }
    | FUNC LPAREN opt_params RPAREN opt_return_type LBRACE stmt_list RBRACE
    {
        $$ = at(@1, new LambdaExpr(std::unique_ptr<ParamList>($3), std::unique_ptr<StmtList>($7), *$5));
        delete $5;
    }
    | NEW dotted_name LPAREN opt_args RPAREN
    {
        $$ = at(@1, new NewExpr(std::make_unique<IdentExpr>(*$2), std::unique_ptr<ArgList>($4)));
        delete $2;
    }
    | NEW INTSIGN LBRACKET expr RBRACKET
    {
        $$ = at(@1, new NewArrayExpr("int", false, std::unique_ptr<Expr>($4)));
    }
    | NEW FLOATSIGN LBRACKET expr RBRACKET
    {
        $$ = at(@1, new NewArrayExpr("float", true, std::unique_ptr<Expr>($4)));
    }

    /* 内建函数 */
    | STRLEN LPAREN expr RPAREN       { $$ = at(@1, new StrlenExpr(std::unique_ptr<Expr>($3))); }
    | READLN LPAREN RPAREN            { $$ = at(@1, new ReadlnExpr()); }
    | ITOS LPAREN expr RPAREN         { $$ = at(@1, new ItosExpr(std::unique_ptr<Expr>($3))); }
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
        $$ = new TypeInfo{ SymbolKind::Array, *$2, 0, false };
        delete $2;
    }
    |
    LBRACKET dim_list RBRACKET base_type
    {
        if ($4->kind != SymbolKind::Int && $4->kind != SymbolKind::Float) {
            reportErrorAt("语法分析", @4.first_line, @4.first_column, "数组元素仅支持数值类型，请使用 vector");
        }
        $$ = new TypeInfo{ SymbolKind::Array, *$2, 0, $4->isFloat };
        $$->intBits = $4->intBits;
        delete $2;
        delete $4;
    }
    | STAR type_info %prec DEREF
    {
        $$ = new TypeInfo(*$2);
        $$->pointerLevel += 1;
        if ($$->kind == SymbolKind::Int || $$->kind == SymbolKind::Pointer || $$->kind == SymbolKind::Float) {
            $$->kind = SymbolKind::Pointer;
        }
        delete $2;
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
    /* empty */
    {
        $$ = new std::vector<TypeInfo>();
    }
    | type_list
    {
        $$ = $1;
    }
    ;

base_type:
    INTSIGN       { $$ = new TypeInfo(makeType(SymbolKind::Int)); }
    | I64SIGN     { $$ = new TypeInfo(makeType(SymbolKind::Int, 64)); }
    | BOOLSIGN    { $$ = new TypeInfo(makeType(SymbolKind::Int, 1)); }
    | BYTESIGN    { $$ = new TypeInfo(makeType(SymbolKind::Int, 8)); }
    | VOIDSIGN    { $$ = new TypeInfo(makeType(SymbolKind::Invalid)); $$->isVoid = true; }
    | FLOATSIGN   { $$ = new TypeInfo(makeType(SymbolKind::Float)); }
    | STRINGSIGN  { $$ = new TypeInfo(makeType(SymbolKind::String)); }
    | dotted_name
    {
        /* error 是内建类的对象引用，可以为 nil */
        $$ = new TypeInfo{ SymbolKind::Class, {}, *$1 == "error" ? 1 : 0, false, *$1 };
        delete $1;
    }
    | FUNC LPAREN opt_type_list RPAREN opt_return_type
    {
        $$ = new TypeInfo(makeFuncType(*$5, *$3));
        delete $3;
        delete $5;
    }
    | VECTOR LT type_info GT                 { $$ = genericType(SymbolKind::Vector, $3); }
    | MAP LT type_info COMMA type_info GT    { $$ = genericType(SymbolKind::Map, $3, $5); }
    | DEQUE LT type_info GT                  { $$ = genericType(SymbolKind::Deque, $3); }
    | QUEUE LT type_info GT                  { $$ = genericType(SymbolKind::Queue, $3); }
    | CHANNEL LT type_info GT                { $$ = genericType(SymbolKind::Channel, $3); }
    | CHANNEL LT type_info COMMA NUMBER GT
    {
        $$ = genericType(SymbolKind::Channel, $3);
        $$->channelCapacity = $5;
    }
    ;
