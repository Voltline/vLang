%option noyymore noinput nounput
%option yylineno
%{
#include "ast.h"
#include "errorReporter.h"
#include "parser.tab.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <iostream>
int yycolumn = 1;
extern bool hasError;

void updateLocationAndColumn() 
{
    yylloc.first_line = yylineno;
    yylloc.first_column = yycolumn;
    yylloc.last_line = yylineno;
    yylloc.last_column = yycolumn + yyleng - 1;
    yycolumn += yyleng;
}

// 类型参数的嵌套深度：其中的 >> 是两个右尖括号而不是移位
static int genericDepth = 0;
static bool genericPending = false;

static int genericKeyword(int token)
{
    updateLocationAndColumn();
    genericPending = true;
    return token;
}

bool usesBuiltinError = false;
%}

letter [a-zA-Z_]
number [0-9]+
floatnumber (([0-9]+\.[0-9]*)|([0-9]*\.[0-9]+))
ident {letter}({letter}|[0-9])*

%%

"program"   { updateLocationAndColumn(); return PROGRAM; }
"func"      { updateLocationAndColumn(); return FUNC; }
"extern"    { updateLocationAndColumn(); return EXTERN; }
"main"      { updateLocationAndColumn(); return MAIN; }
"class"     { updateLocationAndColumn(); return CLASS; }
"extends"   { updateLocationAndColumn(); return EXTENDS; }
"let"       { updateLocationAndColumn(); return LET; }
"if"        { updateLocationAndColumn(); return IF; }
"else"      { updateLocationAndColumn(); return ELSE; }
"while"     { updateLocationAndColumn(); return WHILE; }
"for"       { updateLocationAndColumn(); return FOR; }
"break"     { updateLocationAndColumn(); return BREAK; }
"continue"  { updateLocationAndColumn(); return CONTINUE; }
"enum"      { updateLocationAndColumn(); return ENUM; }
"import"    { updateLocationAndColumn(); return IMPORT; }
"select"    { updateLocationAndColumn(); return SELECT; }
"case"      { updateLocationAndColumn(); return CASE; }
"default"   { updateLocationAndColumn(); return DEFAULT; }
"input"     { updateLocationAndColumn(); return INPUT; }
"output"    { updateLocationAndColumn(); return OUTPUT; }
"return"    { updateLocationAndColumn(); return RETURN; }
"this"      { updateLocationAndColumn(); return THIS; }
"new"       { updateLocationAndColumn(); return NEW; }
"delete"    { updateLocationAndColumn(); return DELETE; }
"nil"       { updateLocationAndColumn(); return NIL; }
"null"      { updateLocationAndColumn(); return NIL; }
"true"      { updateLocationAndColumn(); return TRUE_KW; }
"false"     { updateLocationAndColumn(); return FALSE_KW; }
"int"       { updateLocationAndColumn(); return INTSIGN; }
"i64"       { updateLocationAndColumn(); return I64SIGN; }
"long"      { updateLocationAndColumn(); return I64SIGN; }
"bool"      { updateLocationAndColumn(); return BOOLSIGN; }
"byte"      { updateLocationAndColumn(); return BYTESIGN; }
"char"      { updateLocationAndColumn(); return BYTESIGN; }
"void"      { updateLocationAndColumn(); return VOIDSIGN; }
"float"     { updateLocationAndColumn(); return FLOATSIGN; }
"string"    { updateLocationAndColumn(); return STRINGSIGN; }
"strlen"    { updateLocationAndColumn(); return STRLEN; }
"readln"    { updateLocationAndColumn(); return READLN; }
"itos"      { updateLocationAndColumn(); return ITOS; }
"typename"  { updateLocationAndColumn(); return TYPENAME_KW; }
"fieldcount" { updateLocationAndColumn(); return FIELDCOUNT; }
"methodcount" { updateLocationAndColumn(); return METHODCOUNT; }
"fieldname" { updateLocationAndColumn(); return FIELDNAME; }
"methodname" { updateLocationAndColumn(); return METHODNAME; }
"invoke"  { updateLocationAndColumn(); return INVOKE; }
"vector"    { return genericKeyword(VECTOR); }
"map"       { return genericKeyword(MAP); }
"deque"     { return genericKeyword(DEQUE); }
"queue"     { return genericKeyword(QUEUE); }
"channel"   { return genericKeyword(CHANNEL); }
"spawn"     { updateLocationAndColumn(); return SPAWN; }
"defer"     { updateLocationAndColumn(); return DEFER; }
"try"       { updateLocationAndColumn(); return TRY; }
"override"  { updateLocationAndColumn(); return OVERRIDE; }
"super"     { updateLocationAndColumn(); return SUPER; }
"in"        { updateLocationAndColumn(); return IN; }
"printf"    { updateLocationAndColumn(); return PRINTF; }
"scanf"     { updateLocationAndColumn(); return SCANF; }

{floatnumber} { updateLocationAndColumn(); yylval.fnum = atof(yytext); return FLOATNUMBER; }
{number}    { updateLocationAndColumn(); yylval.num = atoll(yytext); return NUMBER; }

\"([^\"\\]|\\.)*\"  {
                updateLocationAndColumn();
                std::string raw(yytext + 1, yyleng - 2);
                std::string processed;
                for (size_t i = 0; i < raw.size(); ++i) {
                    if (raw[i] == '\\' && i + 1 < raw.size()) {
                        ++i;
                        switch (raw[i]) {
                            case 'n': processed += '\n'; break;
                            case 't': processed += '\t'; break;
                            case 'r': processed += '\r'; break;
                            case '\\': processed += '\\'; break;
                            case '\"': processed += '\"'; break;
                            case '0': processed += '\0'; break;
                            default: processed += raw[i]; break;
                        }
                    } else {
                        processed += raw[i];
                    }
                }
                yylval.strval = new std::string(processed);
                return STRING_LITERAL;
            }

{ident}     { updateLocationAndColumn(); if (!strcmp(yytext, "error")) usesBuiltinError = true; yylval.ident = new std::string{ yytext }; return IDENT; }

"&&"        { updateLocationAndColumn(); return AND; }
"||"        { updateLocationAndColumn(); return OR; }
"!"         { updateLocationAndColumn(); return NOT; }
"=="        { updateLocationAndColumn(); return EQ; }
"!="        { updateLocationAndColumn(); return NEQ; }
"<="        { updateLocationAndColumn(); return LE; }
">>="|">="|">>" {
                if (genericDepth > 0) yyless(1);
                updateLocationAndColumn();
                if (genericDepth > 0) { genericDepth--; return GT; }
                return yyleng == 3 ? SHR_ASSIGN : yytext[1] == '=' ? GE : SHR;
            }
"<"         { updateLocationAndColumn(); if (genericPending) { genericDepth++; genericPending = false; } return LT; }
">"         { updateLocationAndColumn(); if (genericDepth > 0) genericDepth--; return GT; }
"<<"        { updateLocationAndColumn(); return SHL; }
"<<="       { updateLocationAndColumn(); return SHL_ASSIGN; }
"|"         { updateLocationAndColumn(); return PIPE; }
"^"         { updateLocationAndColumn(); return CARET; }
"%="        { updateLocationAndColumn(); return MOD_ASSIGN; }
"&="        { updateLocationAndColumn(); return AND_ASSIGN; }
"|="        { updateLocationAndColumn(); return OR_ASSIGN; }
"^="        { updateLocationAndColumn(); return XOR_ASSIGN; }
"+="        { updateLocationAndColumn(); return PLUS_ASSIGN; }
"-="        { updateLocationAndColumn(); return MINUS_ASSIGN; }
"*="        { updateLocationAndColumn(); return STAR_ASSIGN; }
"/="        { updateLocationAndColumn(); return DIV_ASSIGN; }
"="         { updateLocationAndColumn(); return ASSIGN; }
"&"         { updateLocationAndColumn(); return ANDSIGN; }
"+"         { updateLocationAndColumn(); return PLUS; }
"-"         { updateLocationAndColumn(); return MINUS; }
"*"         { updateLocationAndColumn(); return STAR; }
"/"         { updateLocationAndColumn(); return DIVIDE; }
"%"         { updateLocationAndColumn(); return MOD; }
"~"         { updateLocationAndColumn(); return TILDE; }

"("         { updateLocationAndColumn(); return LPAREN; }
")"         { updateLocationAndColumn(); return RPAREN; }
"{"         { updateLocationAndColumn(); return LBRACE; }
"}"         { updateLocationAndColumn(); return RBRACE; }
"["         { updateLocationAndColumn(); return LBRACKET; }
"]"         { updateLocationAndColumn(); return RBRACKET; }
":"         { updateLocationAndColumn(); return COLON; }
"->"        { updateLocationAndColumn(); return ARROW; }
";"         { updateLocationAndColumn(); return SEMICOLON; }
","         { updateLocationAndColumn(); return COMMA; }
"."         { updateLocationAndColumn(); return DOT; }

[ \t]+      { yycolumn += yyleng; }       // 空格和 Tab 只更新列号
\r?\n       { yycolumn = 1; }             // 换行时更新行号，重置列号
"//".*      { /* 单行注释（兼容文件末尾无换行） */ }
"/*"([^*]|\*+[^*/])*\*+"/" {
                for (int i = 0; i < yyleng; ++i) {
                    if (yytext[i] == '\n') yycolumn = 1;
                    else yycolumn++;
                }
            }

.           {
                std::string msg = std::string{"未知字符 '"} + yytext + "'";
                reportErrorAt("词法分析", yylineno, yycolumn, msg);
                yycolumn += yyleng;
                return yytext[0];
          }

%%

int yywrap() { return 1; }

static void resetScanner()
{
    yylineno = 1;
    yycolumn = 1;
    genericDepth = 0;
    genericPending = false;
}

// 从头扫描一个文件 / 一段内建源码；可多次调用以解析多个源文件
void scanFile(FILE* file)
{
    yyrestart(file);
    resetScanner();
}

void scanText(const char* text)
{
    yy_scan_string(text);
    resetScanner();
}