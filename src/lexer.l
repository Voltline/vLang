%option noyymore noinput nounput
%option yylineno
%x FSTRING FSPEC
%{
#include "ast.h"
#include "errorReporter.h"
#include "parser.tab.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <iostream>
#include <vector>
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

// 源码中用到了由内建源码提供的声明（error、parse_int、readln 的双值形式）
bool usesPrelude = false;

// 括号嵌套深度；f 字符串的 {} 内是普通词法，栈中记录进入时的深度，以识别与之配对的 }
static int bracketDepth = 0;
static std::vector<int> interpolations;

int lexerDepth() { return bracketDepth; }

static bool atInterpolationEnd()
{
    return !interpolations.empty() && interpolations.back() == bracketDepth;
}

static std::string unescape(const char* text, size_t size, bool isFormat)
{
    std::string result;
    for (size_t i = 0; i < size; ++i) {
        const char c = text[i];
        if (c == '\\' && i + 1 < size) {
            switch (text[++i]) {
            case 'n': result += '\n'; break;
            case 't': result += '\t'; break;
            case 'r': result += '\r'; break;
            case '0': result += '\0'; break;
            case 'x': // \xHH：恰好两位十六进制数
                if (i + 2 < size && isxdigit((unsigned char)text[i + 1]) && isxdigit((unsigned char)text[i + 2])) {
                    result += static_cast<char>(std::stoi(std::string(text + i + 1, 2), nullptr, 16));
                    i += 2;
                } else {
                    reportErrorAt("词法分析", yylloc.first_line, yylloc.first_column, "\\x 之后需要两位十六进制数，如 \\x1b");
                }
                break;
            default:  result += text[i]; break;
            }
        } else {
            result += c;
            if (isFormat && (c == '{' || c == '}')) ++i; // {{ 与 }} 表示花括号本身
        }
    }
    return result;
}
%}

letter [a-zA-Z_]
number [0-9]+
floatnumber (([0-9]+\.[0-9]*)|([0-9]*\.[0-9]+))
ident {letter}({letter}|[0-9])*

%%

"func"      { updateLocationAndColumn(); return FUNC; }
"extern"    { updateLocationAndColumn(); return EXTERN; }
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
"return"    { updateLocationAndColumn(); return RETURN; }
"this"      { updateLocationAndColumn(); return THIS; }
"new"       { updateLocationAndColumn(); return NEW; }
"delete"    { updateLocationAndColumn(); return DELETE; }
"nil"       { updateLocationAndColumn(); return NIL; }
"true"      { updateLocationAndColumn(); return TRUE_KW; }
"false"     { updateLocationAndColumn(); return FALSE_KW; }
"int"       { updateLocationAndColumn(); return INTSIGN; }
"i64"       { updateLocationAndColumn(); return I64SIGN; }
"bool"      { updateLocationAndColumn(); return BOOLSIGN; }
"byte"      { updateLocationAndColumn(); return BYTESIGN; }
"void"      { updateLocationAndColumn(); return VOIDSIGN; }
"float"     { updateLocationAndColumn(); return FLOATSIGN; }
"string"    { updateLocationAndColumn(); return STRINGSIGN; }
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

{floatnumber} { updateLocationAndColumn(); yylval.fnum = atof(yytext); return FLOATNUMBER; }
{number}    { updateLocationAndColumn(); yylval.num = atoll(yytext); return NUMBER; }

\"([^\"\\]|\\.)*\"  {
                updateLocationAndColumn();
                yylval.strval = new std::string(unescape(yytext + 1, yyleng - 2, false));
                return STRING_LITERAL;
            }
'([^'\\\n]|\\.|\\x[0-9a-fA-F]*)[\x80-\xBF]*'  {
                updateLocationAndColumn();
                const std::string value = unescape(yytext + 1, yyleng - 2, false);
                if (value.size() > 1) {
                    reportErrorAt("词法分析", yylloc.first_line, yylloc.first_column, "字符字面量只能是一个字节，其他字符请使用字符串");
                }
                yylval.num = static_cast<unsigned char>(value[0]);
                return CHAR_LITERAL;
            }

f\"         { updateLocationAndColumn(); BEGIN(FSTRING); return FSTR_BEGIN; }
<FSTRING>([^\"\\{}]|\\.|"{{"|"}}")+ {
                updateLocationAndColumn();
                yylval.strval = new std::string(unescape(yytext, yyleng, true));
                return FSTR_TEXT;
            }
<FSTRING>"{"  { updateLocationAndColumn(); interpolations.push_back(bracketDepth); BEGIN(INITIAL); return FSTR_OPEN; }
<FSTRING>\"   { updateLocationAndColumn(); BEGIN(INITIAL); return FSTR_END; }
<FSTRING>"}"  {
                reportErrorAt("词法分析", yylineno, yycolumn, "f 字符串中的 } 需要写作 }}");
                updateLocationAndColumn();
            }
<FSTRING,FSPEC><<EOF>> {
                reportErrorAt("词法分析", yylineno, yycolumn, "f 字符串没有结束");
                BEGIN(INITIAL);
                return 0;
            }
<FSPEC>[^}\"\n]*"}" {
                updateLocationAndColumn();
                interpolations.pop_back();
                yylval.strval = new std::string(yytext, yyleng - 1);
                BEGIN(FSTRING);
                return FSTR_SPEC;
            }
<FSPEC>.|\n {
                reportErrorAt("词法分析", yylineno, yycolumn, "f 字符串的格式说明没有以 } 结束");
                interpolations.pop_back();
                BEGIN(INITIAL);
            }

{ident}     { updateLocationAndColumn(); if (!strcmp(yytext, "error") || !strcmp(yytext, "parse_int") || !strcmp(yytext, "readln")) usesPrelude = true; yylval.ident = new std::string{ yytext }; return IDENT; }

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

"("         { updateLocationAndColumn(); bracketDepth++; return LPAREN; }
")"         { updateLocationAndColumn(); bracketDepth--; return RPAREN; }
"{"         { updateLocationAndColumn(); bracketDepth++; return LBRACE; }
"}"         {
                updateLocationAndColumn();
                if (atInterpolationEnd()) { interpolations.pop_back(); BEGIN(FSTRING); return FSTR_CLOSE; }
                bracketDepth--;
                return RBRACE;
            }
"["         { updateLocationAndColumn(); bracketDepth++; return LBRACKET; }
"]"         { updateLocationAndColumn(); bracketDepth--; return RBRACKET; }
":"         {
                updateLocationAndColumn();
                if (!atInterpolationEnd()) return COLON;
                BEGIN(FSPEC);
            }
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
    bracketDepth = 0;
    interpolations.clear();
    BEGIN(INITIAL);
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