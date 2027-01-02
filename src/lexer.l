%option noyymore noinput nounput
%option yylineno
%x FSTRING FSPEC COMMENT
%{
#include "ast.h"
#include "errorReporter.h"
#include "parser.tab.hpp"
#include <unordered_map>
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

// 内建的泛型类型名后面跟着类型实参（vector<int>）：返回它的记号，并把下一个 < 当作类型实参的开始。
// 不是内建名字时返回 0
static int builtinGeneric(const char* text)
{
    static const std::unordered_map<std::string, int> tokens{
        { "vector", VECTOR }, { "map", MAP }, { "deque", DEQUE }, { "queue", QUEUE },
        { "channel", CHANNEL }, { "span", SPAN_KW }, { "rawptr", RAWPTR_KW },
        { "atomic", SYNC_KW }, { "mutex", SYNC_KW }, { "rwlock", SYNC_KW }, { "simd", SIMD_KW },
    };
    auto it = tokens.find(text);
    if (it == tokens.end()) return 0;
    if (it->second == SYNC_KW) yylval.ident = new std::string{ text };
    return it->second;
}

// 源码中用到了由内建源码提供的声明（error、parse_int、readln 的双值形式）
bool usesPrelude = false;

// 括号嵌套深度；f 字符串的 {} 内是普通词法，栈中记录进入时的深度，以识别与之配对的 }
static int bracketDepth = 0;
static std::vector<int> interpolations;
static int commentStartLine = 1;
static int commentStartCol = 1;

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
            const char esc = text[++i];
            switch (esc) {
            case 'n':  result += '\n'; break;
            case 't':  result += '\t'; break;
            case 'r':  result += '\r'; break;
            case '0':  result += '\0'; break;
            case 'a':  result += '\a'; break;
            case 'b':  result += '\b'; break;
            case 'f':  result += '\f'; break;
            case 'v':  result += '\v'; break;
            case '\\': result += '\\'; break;
            case '"':  result += '"'; break;
            case '\'': result += '\''; break;
            case 'x': // \xHH：恰好两位十六进制数
                if (i + 2 < size && isxdigit((unsigned char)text[i + 1]) && isxdigit((unsigned char)text[i + 2])) {
                    result += static_cast<char>(std::stoi(std::string(text + i + 1, 2), nullptr, 16));
                    i += 2;
                } else {
                    reportErrorAt("词法分析", yylloc.first_line, yylloc.first_column, "\\x 之后需要两位十六进制数，如 \\x1b");
                }
                break;
            default:
                reportErrorAt("词法分析", yylloc.first_line, yylloc.first_column,
                              std::string("未知的转义序列 '\\") + esc + "'");
                result += esc;
                break;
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
floatexp ([eE][+-]?[0-9]+)
floatbase (([0-9]+\.[0-9]*)|([0-9]*\.[0-9]+))
floatnumber ({floatbase}{floatexp}?|[0-9]+{floatexp})
ident {letter}({letter}|[0-9])*

%%

"func"      { updateLocationAndColumn(); return FUNC; }
"extern"    { updateLocationAndColumn(); return EXTERN; }
"export"    { updateLocationAndColumn(); return EXPORT_KW; }
"@section"  { updateLocationAndColumn(); return AT_SECTION; }
"@link_name" { updateLocationAndColumn(); return AT_LINK_NAME; }
"@target_feature" { updateLocationAndColumn(); return AT_TARGET_FEATURE; }
"@dispatch" { updateLocationAndColumn(); return AT_DISPATCH; }
"class"     { updateLocationAndColumn(); return CLASS; }
"struct"    { updateLocationAndColumn(); return STRUCT_KW; }
"union"     { updateLocationAndColumn(); return UNION_KW; }
"@packed"   { updateLocationAndColumn(); return AT_PACKED; }
"@align"    { updateLocationAndColumn(); return AT_ALIGN; }
"extends"   { updateLocationAndColumn(); return EXTENDS; }
"implements" { updateLocationAndColumn(); return IMPLEMENTS; }
"interface" { updateLocationAndColumn(); return INTERFACE; }
"operator"  { updateLocationAndColumn(); return OPERATOR; }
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
"match"     { updateLocationAndColumn(); return MATCH_KW; }
"case"      { updateLocationAndColumn(); return CASE; }
"default"   { updateLocationAndColumn(); return DEFAULT; }
"return"    { updateLocationAndColumn(); return RETURN; }
"this"      { updateLocationAndColumn(); return THIS; }
"new"       { updateLocationAndColumn(); return NEW; }
"delete"    { updateLocationAndColumn(); return DELETE; }
"weak"      { updateLocationAndColumn(); return WEAK; }
"nil"       { updateLocationAndColumn(); return NIL; }
"true"      { updateLocationAndColumn(); return TRUE_KW; }
"false"     { updateLocationAndColumn(); return FALSE_KW; }
"int"       { updateLocationAndColumn(); return INTSIGN; }
"i8"        { updateLocationAndColumn(); return I8SIGN; }
"i16"       { updateLocationAndColumn(); return I16SIGN; }
"i32"       { updateLocationAndColumn(); return I32SIGN; }
"i64"       { updateLocationAndColumn(); return I64SIGN; }
"isize"     { updateLocationAndColumn(); return ISIZESIGN; }
"u8"        { updateLocationAndColumn(); return U8SIGN; }
"u16"       { updateLocationAndColumn(); return U16SIGN; }
"u32"       { updateLocationAndColumn(); return U32SIGN; }
"u64"       { updateLocationAndColumn(); return U64SIGN; }
"usize"     { updateLocationAndColumn(); return USIZESIGN; }
"bool"      { updateLocationAndColumn(); return BOOLSIGN; }
"byte"      { updateLocationAndColumn(); return BYTESIGN; }
"void"      { updateLocationAndColumn(); return VOIDSIGN; }
"float"     { updateLocationAndColumn(); return FLOATSIGN; }
"f32"       { updateLocationAndColumn(); return F32SIGN; }
"f64"       { updateLocationAndColumn(); return F64SIGN; }
"string"    { updateLocationAndColumn(); return STRINGSIGN; }
"const"     { updateLocationAndColumn(); return CONST_KW; }
"readonly"  { updateLocationAndColumn(); return READONLY_KW; }
"@if"       { updateLocationAndColumn(); return AT_IF; }
"typename"  { updateLocationAndColumn(); return TYPENAME_KW; }
"sizeof"    { updateLocationAndColumn(); return SIZEOF_KW; }
"alignof"   { updateLocationAndColumn(); return ALIGNOF_KW; }
"offsetof"  { updateLocationAndColumn(); return OFFSETOF_KW; }
"fieldcount" { updateLocationAndColumn(); return FIELDCOUNT; }
"methodcount" { updateLocationAndColumn(); return METHODCOUNT; }
"fieldname" { updateLocationAndColumn(); return FIELDNAME; }
"methodname" { updateLocationAndColumn(); return METHODNAME; }
"invoke"  { updateLocationAndColumn(); return INVOKE; }
    /* 内建的泛型类型名不是关键字：只有后面跟着类型实参时（vector<int>）才是类型，
       否则是普通名字（变量、字段、方法 map、span、queue 等）。不带类型参数的 mutex、condvar 等在语义分析中识别 */
("vector"|"map"|"deque"|"queue"|"channel"|"span"|"rawptr"|"atomic"|"mutex"|"rwlock"|"simd")/[ \t]*"<"[A-Za-z0-9_ \t,.:\[\]<>()\-]*">" {
                updateLocationAndColumn();
                genericPending = true;
                return builtinGeneric(yytext);
            }
"unsafe"    { updateLocationAndColumn(); return UNSAFE_KW; }
"pub"       { updateLocationAndColumn(); return PUB; }
"asm"       { updateLocationAndColumn(); return ASM_KW; }
"spawn"/[ \t]*("("|"->") { updateLocationAndColumn(); usesPrelude = true; return SPAWN; }
"async"/[ \t\r\n]*("func"|"{"|"("|"->") { updateLocationAndColumn(); usesPrelude = true; return ASYNC; }
"await"     { updateLocationAndColumn(); usesPrelude = true; return AWAIT; }
"spawn"     { updateLocationAndColumn(); return SPAWN; }
"job"/[ \t\r\n]*"{" { updateLocationAndColumn(); usesPrelude = true; return JOB_BLOCK; }
"defer"     { updateLocationAndColumn(); return DEFER; }
"try"       { updateLocationAndColumn(); return TRY; }
"override"  { updateLocationAndColumn(); return OVERRIDE; }
"super"     { updateLocationAndColumn(); return SUPER; }
"in"        { updateLocationAndColumn(); return IN; }

0[xX][0-9a-fA-F][0-9a-fA-F_]* {
                updateLocationAndColumn();
                std::string s;
                for (int i = 2; i < yyleng; ++i) if (yytext[i] != '_') s += yytext[i];
                yylval.num = static_cast<long long>(std::strtoull(s.c_str(), nullptr, 16));
                return NUMBER;
            }
0[bB][01][01_]* {
                updateLocationAndColumn();
                std::string s;
                for (int i = 2; i < yyleng; ++i) if (yytext[i] != '_') s += yytext[i];
                yylval.num = static_cast<long long>(std::strtoull(s.c_str(), nullptr, 2));
                return NUMBER;
            }
0[oO][0-7][0-7_]* {
                updateLocationAndColumn();
                std::string s;
                for (int i = 2; i < yyleng; ++i) if (yytext[i] != '_') s += yytext[i];
                yylval.num = static_cast<long long>(std::strtoull(s.c_str(), nullptr, 8));
                return NUMBER;
            }
{floatnumber} { updateLocationAndColumn(); yylval.fnum = std::strtod(yytext, nullptr); return FLOATNUMBER; }
({floatbase}|[0-9]+)[eE][+-]?[a-zA-Z0-9_]* {
                updateLocationAndColumn();
                reportErrorSpan("词法分析", yylloc.first_line, yylloc.first_column, yylloc.last_line, yylloc.last_column,
                                std::string("非法的数字字面量 '") + yytext + "'");
                yylval.fnum = 0.0;
                return FLOATNUMBER;
            }
{floatnumber}[a-zA-Z_][a-zA-Z0-9_]* {
                updateLocationAndColumn();
                reportErrorSpan("词法分析", yylloc.first_line, yylloc.first_column, yylloc.last_line, yylloc.last_column,
                                std::string("非法的数字字面量 '") + yytext + "'");
                yylval.fnum = 0.0;
                return FLOATNUMBER;
            }
[0-9][0-9_]*[a-zA-Z][a-zA-Z0-9_]* {
                updateLocationAndColumn();
                reportErrorSpan("词法分析", yylloc.first_line, yylloc.first_column, yylloc.last_line, yylloc.last_column,
                                std::string("非法的数字字面量 '") + yytext + "'");
                yylval.num = 0;
                return NUMBER;
            }
[0-9][0-9_]* {
                updateLocationAndColumn();
                std::string s;
                for (int i = 0; i < yyleng; ++i) if (yytext[i] != '_') s += yytext[i];
                yylval.num = static_cast<long long>(std::strtoull(s.c_str(), nullptr, 10));
                return NUMBER;
            }

\"([^\"\\\n]|\\.)*\"  {
                updateLocationAndColumn();
                yylval.strval = new std::string(unescape(yytext + 1, yyleng - 2, false));
                return STRING_LITERAL;
            }
\"([^\"\\\n]|\\.)*\r?\n {
                int startCol = yycolumn;
                int line = yylineno - 1; // yylineno 已因匹配末尾 \n 递增
                reportErrorSpan("词法分析", line, startCol, line, startCol + yyleng - 2,
                                "字符串字面量未闭合（缺少结束引号 \"）", "\"");
                yylloc.first_line = yylloc.last_line = line;
                yylloc.first_column = startCol;
                yylloc.last_column = startCol + yyleng - 2;
                yycolumn = 1;
                yylval.strval = new std::string("");
                return STRING_LITERAL;
            }
\"([^\"\\\n]|\\.)* {
                updateLocationAndColumn();
                reportErrorSpan("词法分析", yylloc.first_line, yylloc.first_column, yylloc.last_line, yylloc.last_column,
                                "字符串字面量到达文件末尾仍未闭合（缺少结束引号 \"）", "\"");
                yylval.strval = new std::string("");
                return STRING_LITERAL;
            }
''          {
                updateLocationAndColumn();
                reportErrorSpan("词法分析", yylloc.first_line, yylloc.first_column, yylloc.last_line, yylloc.last_column,
                                "字符字面量不能为空");
                yylval.num = 0;
                return CHAR_LITERAL;
            }
'([^'\\\n]|\\.|\\x[0-9a-fA-F]*)[\x80-\xBF]*'  {
                updateLocationAndColumn();
                const std::string value = unescape(yytext + 1, yyleng - 2, false);
                if (value.size() > 1) {
                    reportErrorSpan("词法分析", yylloc.first_line, yylloc.first_column, yylloc.last_line, yylloc.last_column,
                                    "字符字面量只能是一个字节，其他字符请使用字符串");
                }
                yylval.num = value.empty() ? 0 : static_cast<unsigned char>(value[0]);
                return CHAR_LITERAL;
            }
'([^'\\\n]|\\.)*\r?\n {
                int startCol = yycolumn;
                int line = yylineno - 1;
                reportErrorSpan("词法分析", line, startCol, line, startCol + yyleng - 2,
                                "字符字面量未闭合（缺少结束单引号 '）", "'");
                yylloc.first_line = yylloc.last_line = line;
                yylloc.first_column = startCol;
                yylloc.last_column = startCol + yyleng - 2;
                yycolumn = 1;
                yylval.num = 0;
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

{ident}/"<"[A-Za-z0-9_ \t,.:\[\]<>]*">"[ \t]*([(){}\[\];:,.\n]|"->"|=[^=]) {
                /* 紧跟类型实参的名字（Box<int>、max<T>(...)）：其中的 > 与 >> 都是右尖括号 */
                updateLocationAndColumn();
                genericPending = true;
                if (int token = builtinGeneric(yytext)) return token;
                yylval.ident = new std::string{ yytext };
                return GENERIC_IDENT;
            }
{ident}     {
                updateLocationAndColumn();
                if (!strcmp(yytext, "error") || !strcmp(yytext, "parse_int") || !strcmp(yytext, "readln")
                    || !strcmp(yytext, "parallel_chunks") || !strcmp(yytext, "parallel_reduce")
                    || !strcmp(yytext, "counters_enabled") || !strcmp(yytext, "set_counters")
                    || !strcmp(yytext, "reset_counters") || !strcmp(yytext, "alloc_counters")
                    || !strcmp(yytext, "job") || !strcmp(yytext, "Executor") || !strcmp(yytext, "qos")
                    || !strcmp(yytext, "pool") || !strcmp(yytext, "threads") || !strcmp(yytext, "set_default_executor")
                    || !strcmp(yytext, "task") || !strcmp(yytext, "task_group") || !strcmp(yytext, "parallel_for")) {
                    usesPrelude = true;
                }
                yylval.ident = new std::string{ yytext };
                return IDENT;
            }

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
"..."       { updateLocationAndColumn(); return ELLIPSIS; }
"."         { updateLocationAndColumn(); return DOT; }

[ \t]+      { yycolumn += yyleng; }       // 空格和 Tab 只更新列号
\r?\n       { yycolumn = 1; }             // 换行时更新行号，重置列号
"//".*      { /* 单行注释（兼容文件末尾无换行） */ }
"/*"        {
                commentStartLine = yylineno;
                commentStartCol = yycolumn;
                yycolumn += 2;
                BEGIN(COMMENT);
            }
<COMMENT>"*/" { yycolumn += 2; BEGIN(INITIAL); }
<COMMENT>\r?\n { yycolumn = 1; }
<COMMENT>.  { yycolumn += 1; }
<COMMENT><<EOF>> {
                reportErrorSpan("词法分析", commentStartLine, commentStartCol, commentStartLine, commentStartCol + 1,
                                "多行注释未闭合（缺少结束标记 */）");
                BEGIN(INITIAL);
                return 0;
            }

.           {
                std::string msg = std::string{"未知字符 '"} + yytext + "'";
                reportErrorSpan("词法分析", yylineno, yycolumn, yylineno, yycolumn, msg);
                yycolumn += yyleng;
                // 跳过未知字符继续扫描，避免向语法分析器吐出无效单字节触发级联报错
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