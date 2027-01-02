// vlangfmt：vLang 源码格式化。
// 按词法单元工作，保留原来的换行与注释，只统一缩进（4 个空格）、词之间的空格、空行与行尾。
// 输出重新分词后必须与输入的词法单元完全一致，否则不写入（保证格式化不改变程序）
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

enum class Kind { Word, Number, Str, Char, Op, AngleOpen, AngleClose, Attr, LineComment, BlockComment, Unknown };

struct Token {
    Kind kind;
    std::string text;
    int newlines = 0; // 前面的换行数
    int gap = 0;      // 同一行内前面的空白宽度
};

bool isIdentStart(char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_'; }
bool isIdentChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// 与 lexer.l 相同的判断：紧跟类型实参的名字（Box<int>、max<T>(...)），其中的 < > 是尖括号
bool startsTypeArgs(const std::string& src, size_t pos)
{
    static const std::regex pattern(R"(^<[A-Za-z0-9_ \t,.:\[\]<>]*>[ \t]*([(){}\[\];:,.\n]|->|=[^=]))");
    size_t end = src.find('\n', pos);
    end = end == std::string::npos ? src.size() : end + 1;
    if (end < src.size()) ++end; // =[^=] 需要多看一个字符
    if (std::regex_search(src.begin() + static_cast<long>(pos), src.begin() + static_cast<long>(end), pattern)) return true;
    // 类型里的 vector<func(int) -> int>：同一行内找到配对的 >，中间括号平衡且没有语句级的符号
    if (pos + 1 >= src.size() || src[pos + 1] == ' ' || src[pos + 1] == '=' || src[pos + 1] == '<') return false;
    int angles = 0, parens = 0;
    for (size_t i = pos; i < src.size(); ++i) {
        const char c = src[i];
        if (c == '\n' || c == ';' || c == '{' || c == '}' || c == '"' || c == '\'') return false;
        if ((c == '&' || c == '|') && i + 1 < src.size() && src[i + 1] == c) return false;
        if (c == '(' || c == '[') ++parens;
        else if (c == ')' || c == ']') { if (--parens < 0) return false; }
        else if (c == '-' && i + 1 < src.size() && src[i + 1] == '>') ++i;
        else if (c == '<') ++angles;
        else if (c == '>') { if (--angles == 0) return parens == 0; }
    }
    return false;
}

std::vector<Token> tokenize(const std::string& src)
{
    static const char* const ops[] = { ">>=", "<<=", "...", "&&", "||", "==", "!=", "<=", ">=", ">>", "<<", "->",
                                       "%=", "&=", "|=", "^=", "+=", "-=", "*=", "/=" };
    std::vector<Token> tokens;
    int newlines = 0, gap = 0;
    bool genericPending = false;
    int genericDepth = 0;
    size_t i = 0;
    auto push = [&](Kind kind, size_t start) {
        tokens.push_back({ kind, src.substr(start, i - start), newlines, gap });
        newlines = 0;
        gap = 0;
    };
    // 普通字符串或字符字面量：到未转义的结束引号或行尾
    auto quoted = [&](char quote) {
        ++i;
        while (i < src.size() && src[i] != quote && src[i] != '\n') i += src[i] == '\\' && i + 1 < src.size() ? 2 : 1;
        if (i < src.size() && src[i] == quote) ++i;
    };
    while (i < src.size()) {
        const char c = src[i];
        if (c == '\n') {
            ++newlines;
            gap = 0;
            ++i;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r') {
            gap += c == '\t' ? 4 : c == ' ' ? 1 : 0;
            ++i;
            continue;
        }
        const size_t start = i;
        if (c == '/' && i + 1 < src.size() && src[i + 1] == '/') {
            while (i < src.size() && src[i] != '\n') ++i;
            push(Kind::LineComment, start);
        } else if (c == '/' && i + 1 < src.size() && src[i + 1] == '*') {
            size_t end = src.find("*/", i + 2);
            i = end == std::string::npos ? src.size() : end + 2;
            push(Kind::BlockComment, start);
        } else if (c == 'f' && i + 1 < src.size() && src[i + 1] == '"') {
            // f 字符串：{{ }} 是字面的花括号；{...} 中是表达式，可以含字符串和花括号
            i += 2;
            int depth = 0;
            while (i < src.size()) {
                const char d = src[i];
                if (depth == 0) {
                    if (d == '"') { ++i; break; }
                    if (d == '\\') { i += 2; continue; }
                    if ((d == '{' || d == '}') && i + 1 < src.size() && src[i + 1] == d) { i += 2; continue; }
                    if (d == '{') ++depth;
                    ++i;
                } else if (d == '"') {
                    quoted('"');
                } else if (d == '\'') {
                    quoted('\'');
                } else {
                    if (d == '{') ++depth;
                    else if (d == '}') --depth;
                    ++i;
                }
            }
            push(Kind::Str, start);
        } else if (c == '"') {
            quoted('"');
            push(Kind::Str, start);
        } else if (c == '\'') {
            quoted('\'');
            push(Kind::Char, start);
        } else if (std::isdigit(static_cast<unsigned char>(c))
                   || (c == '.' && i + 1 < src.size() && std::isdigit(static_cast<unsigned char>(src[i + 1])))) {
            const bool radix = c == '0' && i + 1 < src.size() && std::strchr("xXbBoO", src[i + 1]);
            if (radix) {
                i += 2;
                while (i < src.size() && isIdentChar(src[i])) ++i;
            } else {
                auto hasExponent = [&](size_t pos) {
                    if (pos >= src.size() || (src[pos] != 'e' && src[pos] != 'E')) return false;
                    size_t j = pos + 1;
                    if (j < src.size() && (src[j] == '+' || src[j] == '-')) ++j;
                    return j < src.size() && std::isdigit(static_cast<unsigned char>(src[j]));
                };
                if (c == '.') ++i;
                while (i < src.size() && (std::isdigit(static_cast<unsigned char>(src[i])) || src[i] == '_')) ++i;
                if (c != '.' && i < src.size() && src[i] == '.'
                    && (i + 1 >= src.size()
                        || (!isIdentStart(src[i + 1]) && src[i + 1] != '.')
                        || hasExponent(i + 1))) {
                    ++i;
                    while (i < src.size() && (std::isdigit(static_cast<unsigned char>(src[i])) || src[i] == '_')) ++i;
                }
                if (hasExponent(i)) {
                    ++i;
                    if (i < src.size() && (src[i] == '+' || src[i] == '-')) ++i;
                    while (i < src.size() && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
                }
                while (i < src.size() && isIdentChar(src[i])) ++i;
            }
            push(Kind::Number, start);
        } else if (c == '@' && i + 1 < src.size() && isIdentStart(src[i + 1])) {
            ++i;
            while (i < src.size() && isIdentChar(src[i])) ++i;
            push(Kind::Attr, start);
        } else if (isIdentStart(c)) {
            while (i < src.size() && isIdentChar(src[i])) ++i;
            push(Kind::Word, start);
            if (i < src.size() && src[i] == '<' && startsTypeArgs(src, i)) genericPending = true;
        } else if (c == '<' && genericPending) {
            ++i;
            genericPending = false;
            ++genericDepth;
            push(Kind::AngleOpen, start);
        } else if (c == '>' && genericDepth > 0) {
            ++i;
            --genericDepth;
            push(Kind::AngleClose, start);
        } else {
            genericPending = false;
            size_t len = 0;
            for (const char* op : ops) {
                const size_t n = std::strlen(op);
                if (src.compare(i, n, op) == 0) { len = n; break; }
            }
            if (len == 0 && std::strchr("+-*/%=<>!&|^~()[]{},;:.?", c)) len = 1;
            if (len == 0) {
                // 其他字符（包括 UTF-8 多字节字符）原样保留
                i += 1;
                while (i < src.size() && (static_cast<unsigned char>(src[i]) & 0xC0) == 0x80) ++i;
                push(Kind::Unknown, start);
                continue;
            }
            i += len;
            push(Kind::Op, start);
        }
    }
    return tokens;
}

bool is(const Token* t, const char* text) { return t && t->kind == Kind::Op && t->text == text; }

bool isControlWord(const Token* t)
{
    static const std::set<std::string> words{ "if", "while", "for", "match", "select", "return", "in", "case", "default",
                                              "try", "defer", "spawn", "async", "await", "delete", "else", "unsafe" };
    return t && t->kind == Kind::Word && words.count(t->text);
}

bool isOpener(const Token& t) { return t.kind == Kind::Op && (t.text == "(" || t.text == "[" || t.text == "{"); }
bool isCloser(const Token& t) { return t.kind == Kind::Op && (t.text == ")" || t.text == "]" || t.text == "}"); }

// 二元运算符（用于判断续行）
bool isInfix(const Token* t)
{
    static const std::set<std::string> infix{ "&&", "||", "==", "!=", "<=", ">=", "<", ">", "<<", ">>", "->", "+", "-",
                                              "*", "/", "%", "|", "^", "&", "=", "+=", "-=", "*=", "/=", "%=",
                                              "&=", "|=", "^=", "<<=", ">>=" };
    return t && t->kind == Kind::Op && infix.count(t->text);
}

// prev 之后的 + - * & 是一元运算符吗
bool unaryAfter(const Token* prev)
{
    if (!prev) return true;
    if (prev->kind == Kind::Op) return prev->text != ")" && prev->text != "]";
    return isControlWord(prev);
}

// 同一行内 a 与 b 之间的空白
std::string spacing(const Token* before, const Token& a, const Token& b)
{
    const std::string kept = b.gap > 0 ? " " : "";
    if (b.kind == Kind::LineComment || b.kind == Kind::BlockComment) return std::string(std::max(1, b.gap), ' ');
    if (a.kind == Kind::BlockComment) return kept;
    if (a.kind == Kind::Unknown || b.kind == Kind::Unknown) return kept;
    if (a.kind == Kind::AngleOpen || b.kind == Kind::AngleOpen || b.kind == Kind::AngleClose) return "";
    if (a.kind == Kind::AngleClose) {
        // Box<int>(...)、vector<int>[...]、map<K, V>;
        return b.kind == Kind::Op && std::strchr("(),;[].:", b.text[0]) && b.text != "..." ? "" : " ";
    }
    if (is(&b, ",") || is(&b, ";") || is(&b, ")") || is(&b, "]")) return "";
    // 定长数组类型 [4]i32、[2, 2]int
    if (is(&a, "]") && b.kind == Kind::Word && !isControlWord(&b)) return "";
    if (is(&a, "(") || is(&a, "[")) return "";
    if (is(&a, ".") || is(&b, ".")) return "";
    if (is(&a, "...") || is(&b, "...")) return kept;
    if (is(&a, ",") || is(&a, ";")) return " ";
    if (is(&b, ":")) return before && before->kind == Kind::Word && before->text == "enum" ? " " : "";
    if (is(&a, ":")) return " ";
    if (is(&b, "?")) return "";
    const bool nameAfter = before && (is(before, ".") || (before->kind == Kind::Word && before->text == "func"));
    if (is(&b, "(")) {
        if (a.kind == Kind::Word) return isControlWord(&a) && !nameAfter ? " " : "";
        if (a.kind == Kind::Attr) return a.text == "@if" ? " " : "";
        if (is(&a, ")") || is(&a, "]") || a.kind == Kind::Str) return "";
        if ((is(&a, "!") || is(&a, "~")) || ((is(&a, "-") || is(&a, "+") || is(&a, "*") || is(&a, "&")) && unaryAfter(before))) return "";
        return " ";
    }
    if (is(&b, "[")) {
        if (a.kind == Kind::Word) return (isControlWord(&a) || a.text == "readonly" || a.text == "const") && !nameAfter ? " " : "";
        if (is(&a, ")") || is(&a, "]") || a.kind == Kind::Str) return "";
        if ((is(&a, "!") || is(&a, "~")) || ((is(&a, "-") || is(&a, "+") || is(&a, "*") || is(&a, "&")) && unaryAfter(before))) return "";
        return " ";
    }
    if (is(&a, "{")) return is(&b, "}") ? "" : " ";
    if (is(&b, "{") || is(&a, "}") || is(&b, "}")) return " ";
    if (is(&a, "!") || is(&a, "~")) return "";
    if ((is(&a, "-") || is(&a, "+") || is(&a, "*") || is(&a, "&")) && unaryAfter(before)) return "";
    return " ";
}

std::string rtrim(std::string s)
{
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
    return s;
}

std::string format(const std::vector<Token>& tokens)
{
    // 按原来的换行分行
    std::vector<std::vector<const Token*>> lines;
    std::vector<int> blankBefore;
    for (const auto& t : tokens) {
        if (lines.empty() || t.newlines > 0) {
            lines.emplace_back();
            blankBefore.push_back(lines.size() == 1 ? 0 : std::min(t.newlines - 1, 1));
        }
        lines.back().push_back(&t);
    }
    struct Open { int lineIndent; int inner; char kind; };
    std::vector<Open> stack;
    std::string out;
    const Token* lastCode = nullptr;      // 上一行最后一个非注释词
    const Token* lastLineEnd = nullptr;   // 上一行最后一个词
    for (size_t n = 0; n < lines.size(); ++n) {
        const auto& line = lines[n];
        const Token& first = *line.front();
        int indent;
        if (isCloser(first) && !stack.empty()) {
            indent = stack.back().lineIndent;
        } else {
            indent = stack.empty() ? 0 : stack.back().inner;
            const bool inBlock = stack.empty() || stack.back().kind == '{';
            const bool startsWithOp = first.kind == Kind::Op
                && (first.text == "." || first.text == "&&" || first.text == "||" || first.text == "+" || first.text == "*"
                    || first.text == "/" || first.text == "%" || first.text == "|" || first.text == "^" || first.text == "=="
                    || first.text == "!=" || first.text == "->");
            if (inBlock && (isInfix(lastCode) || startsWithOp)) ++indent;
        }
        // 括号里的续行：原来对齐到更右边的列时保留（参数对齐）
        int column = indent * 4;
        if (!stack.empty() && stack.back().kind != '{' && !isCloser(first) && first.gap > column) column = first.gap;
        int blanks = blankBefore[n];
        if (is(lastLineEnd, "{") || isCloser(first)) blanks = 0;
        out.append(static_cast<size_t>(blanks), '\n');
        out.append(static_cast<size_t>(column), ' ');
        const Token* prev = nullptr;
        const Token* before = nullptr;
        std::string text;
        bool operatorName = false; // operator 后面到 ( 为止是运算符名：operator *(、operator []=(
        for (const Token* t : line) {
            if (prev && operatorName) text += prev->text == "operator" ? " " : "";
            else if (prev) text += spacing(before, *prev, *t);
            if (t->kind == Kind::Word && t->text == "operator") operatorName = true;
            else if (is(t, "(") && operatorName && prev && prev->text != "operator") operatorName = false;
            text += t->kind == Kind::LineComment ? rtrim(t->text) : t->text;
            if (isOpener(*t)) {
                stack.push_back({ indent, indent + 1, t->text[0] });
            } else if (isCloser(*t) && !stack.empty()) {
                stack.pop_back();
            }
            before = prev;
            prev = t;
            if (t->kind != Kind::LineComment && t->kind != Kind::BlockComment) lastCode = t;
        }
        // 同一行打开了多层括号时，后续行只缩进一层
        if (!stack.empty()) {
            for (auto& open : stack) {
                if (open.lineIndent == indent && open.inner > indent + 1) open.inner = indent + 1;
            }
        }
        out += rtrim(text);
        out += '\n';
        lastLineEnd = line.back();
    }
    return out;
}

bool sameTokens(const std::vector<Token>& a, const std::vector<Token>& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const bool comment = a[i].kind == Kind::LineComment;
        if (a[i].kind != b[i].kind) return false;
        if ((comment ? rtrim(a[i].text) : a[i].text) != (comment ? rtrim(b[i].text) : b[i].text)) return false;
    }
    return true;
}

// 格式化一段源码；失败（输出的词法单元与输入不同）时返回 false
bool formatSource(const std::string& src, std::string& result)
{
    const auto tokens = tokenize(src);
    if (tokens.empty()) {
        result = "";
        return true;
    }
    result = format(tokens);
    return sameTokens(tokens, tokenize(result));
}

void collect(const fs::path& path, std::vector<fs::path>& files)
{
    std::error_code ec;
    if (!fs::is_directory(path, ec)) {
        files.push_back(path);
        return;
    }
    for (auto it = fs::recursive_directory_iterator(path, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        const std::string name = it->path().filename().string();
        if (it->is_directory() && (name.starts_with(".") || name == "build")) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file() && it->path().extension() == ".vl") files.push_back(it->path());
    }
}

void usage()
{
    std::cout << "用法：vlangfmt [-w | -l | --check] [文件或目录...]\n"
                 "  不给文件时格式化标准输入并写到标准输出\n"
                 "  -w        把结果写回文件\n"
                 "  -l        列出格式与 vlangfmt 不一致的文件\n"
                 "  --check   同 -l，有不一致的文件时退出码为 1\n"
                 "目录会递归查找 .vl 文件（跳过隐藏目录和 build）。\n";
}

} // namespace

int main(int argc, char** argv)
{
    bool write = false, list = false, check = false;
    std::vector<fs::path> files;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "-w") write = true;
        else if (a == "-l") list = true;
        else if (a == "--check") check = list = true;
        else if (a == "-h" || a == "--help") { usage(); return 0; }
        else if (a.starts_with("-") && a != "-") { std::cerr << "vlangfmt: 未知选项 " << a << "\n"; usage(); return 2; }
        else collect(a, files);
    }
    if (files.empty()) {
        std::stringstream in;
        in << std::cin.rdbuf();
        std::string result;
        if (!formatSource(in.str(), result)) {
            std::cerr << "vlangfmt: 内部错误：格式化会改变程序，未输出\n";
            return 1;
        }
        std::cout << result;
        return 0;
    }
    int status = 0;
    for (const auto& file : files) {
        std::ifstream in(file, std::ios::binary);
        if (!in) {
            std::cerr << "vlangfmt: 无法读取 " << file.string() << "\n";
            status = 2;
            continue;
        }
        std::stringstream buf;
        buf << in.rdbuf();
        const std::string src = buf.str();
        std::string result;
        if (!formatSource(src, result)) {
            std::cerr << "vlangfmt: " << file.string() << "：内部错误：格式化会改变程序，已跳过\n";
            status = 2;
            continue;
        }
        if (list) {
            if (result != src) {
                std::cout << file.string() << "\n";
                if (check && status == 0) status = 1;
            }
        } else if (write) {
            if (result != src) {
                std::ofstream outFile(file, std::ios::binary | std::ios::trunc);
                outFile << result;
            }
        } else {
            std::cout << result;
        }
    }
    return status;
}
