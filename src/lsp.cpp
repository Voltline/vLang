// vlangc lsp：语言服务器（Language Server Protocol，JSON-RPC over stdio）。
// 每次分析在 fork 出的子进程里运行完整的前端（与命令行编译相同的诊断引擎），结果以 JSON 交回父进程：
// 前端的全局状态不需要重置，前端出错或崩溃也不会带走服务器。
// 支持：诊断、悬停、跳转到定义、文档符号、补全（模块成员、对象的字段和方法、关键字与顶层名字）。
#include "lsp.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ast.h"
#include "codegen_utils.h"
#include "errorReporter.h"
#include "semanticAnalysis.h"
#include "symbol.h"

namespace fs = std::filesystem;

extern std::map<std::string, std::string> gSourceOverlay;
std::unique_ptr<Program> analyzeForTools(const std::string& path, SemanticAnalyzer& analyzer,
                                         const std::vector<fs::path>& extraIncludeDirs);

namespace {

// ===== 最小的 JSON =====

struct JsonMember;

struct Json {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool b = false;
    double num = 0;
    std::string str;
    std::vector<Json> arr;
    std::vector<JsonMember> obj;

    const Json& operator[](const std::string& key) const;
    const Json& operator[](size_t i) const;
    int asInt(int fallback = 0) const { return type == Number ? static_cast<int>(num) : fallback; }
    const std::string& asString() const { return str; }
};

struct JsonMember {
    std::string key;
    Json val;
};

const Json& Json::operator[](const std::string& key) const
{
    static const Json none;
    for (const auto& m : obj) if (m.key == key) return m.val;
    return none;
}

const Json& Json::operator[](size_t i) const
{
    static const Json none;
    return i < arr.size() ? arr[i] : none;
}

struct JsonParser {
    const std::string& s;
    size_t i = 0;
    bool ok = true;

    void ws() { while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i; }
    bool eat(char c)
    {
        ws();
        if (i < s.size() && s[i] == c) { ++i; return true; }
        return false;
    }
    static void appendUtf8(std::string& out, unsigned cp)
    {
        if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    std::string string()
    {
        std::string out;
        ++i; // "
        while (i < s.size() && s[i] != '"') {
            char c = s[i++];
            if (c != '\\') { out += c; continue; }
            if (i >= s.size()) break;
            char e = s[i++];
            switch (e) {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case 'r': out += '\r'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'u': {
                unsigned cp = static_cast<unsigned>(std::strtoul(s.substr(i, 4).c_str(), nullptr, 16));
                i += 4;
                if (cp >= 0xD800 && cp < 0xDC00 && i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                    unsigned lo = static_cast<unsigned>(std::strtoul(s.substr(i + 2, 4).c_str(), nullptr, 16));
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    i += 6;
                }
                appendUtf8(out, cp);
                break;
            }
            default: out += e;
            }
        }
        ++i;
        return out;
    }
    Json value()
    {
        Json v;
        ws();
        if (i >= s.size()) { ok = false; return v; }
        char c = s[i];
        if (c == '{') {
            v.type = Json::Object;
            ++i;
            if (eat('}')) return v;
            do {
                ws();
                if (i >= s.size() || s[i] != '"') { ok = false; return v; }
                std::string key = string();
                if (!eat(':')) { ok = false; return v; }
                Json val = value();
                v.obj.push_back(JsonMember{ std::move(key), std::move(val) });
            } while (ok && eat(','));
            if (!eat('}')) ok = false;
        } else if (c == '[') {
            v.type = Json::Array;
            ++i;
            if (eat(']')) return v;
            do v.arr.push_back(value()); while (ok && eat(','));
            if (!eat(']')) ok = false;
        } else if (c == '"') {
            v.type = Json::String;
            v.str = string();
        } else if (s.compare(i, 4, "true") == 0) { v.type = Json::Bool; v.b = true; i += 4; }
        else if (s.compare(i, 5, "false") == 0) { v.type = Json::Bool; i += 5; }
        else if (s.compare(i, 4, "null") == 0) { i += 4; }
        else {
            size_t start = i;
            while (i < s.size() && (std::isdigit(static_cast<unsigned char>(s[i])) || std::strchr("+-.eE", s[i]))) ++i;
            if (start == i) { ok = false; return v; }
            v.type = Json::Number;
            v.num = std::strtod(s.substr(start, i - start).c_str(), nullptr);
        }
        return v;
    }
};

Json parseJson(const std::string& text, bool* ok = nullptr)
{
    JsonParser p{ text };
    Json v = p.value();
    if (ok) *ok = p.ok;
    return v;
}

std::string q(const std::string& s)
{
    std::string out = "\"";
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                snprintf(buf, sizeof buf, "\\u%04x", c);
                out += buf;
            } else {
                out += static_cast<char>(c);
            }
        }
    }
    return out + "\"";
}

std::string dump(const Json& v)
{
    switch (v.type) {
    case Json::Null: return "null";
    case Json::Bool: return v.b ? "true" : "false";
    case Json::Number: {
        std::ostringstream os;
        os << v.num;
        return os.str();
    }
    case Json::String: return q(v.str);
    case Json::Array: {
        std::string out = "[";
        for (size_t i = 0; i < v.arr.size(); ++i) out += (i ? "," : "") + dump(v.arr[i]);
        return out + "]";
    }
    case Json::Object: {
        std::string out = "{";
        for (size_t i = 0; i < v.obj.size(); ++i) out += (i ? "," : "") + q(v.obj[i].key) + ":" + dump(v.obj[i].val);
        return out + "}";
    }
    }
    return "null";
}

// ===== 子进程：运行前端并收集结果 =====

std::string canonical(const std::string& path)
{
    std::error_code ec;
    return fs::weakly_canonical(path, ec).string();
}

std::string shortName(const std::string& name)
{
    const size_t dot = name.rfind('.');
    return dot == std::string::npos ? name : name.substr(dot + 1);
}

std::string paramsText(const ParamList* params)
{
    std::string text = "(";
    if (params) {
        for (size_t i = 0; i < params->params.size(); ++i) {
            if (i) text += ", ";
            text += params->params[i]->ident + ": " + describeType(params->params[i]->type);
        }
    }
    return text + ")";
}

std::string returnText(const TypeInfo& type)
{
    return type.isVoid && type.pointerLevel == 0 ? "" : " -> " + describeType(type);
}

std::string funcSignature(const Func& f)
{
    return "func " + shortName(f.name->ident) + paramsText(f.params.get()) + returnText(f.returnType);
}

struct Analysis {
    std::unique_ptr<Program> program;
    std::vector<const ASTNode*> refs;
    std::vector<Diagnostic> diagnostics;
    std::map<std::string, const ClassDecl*> classes;
    std::string mainFile;
};

void indexClasses(Analysis& a)
{
    auto add = [&](const Program& p) {
        for (const auto& c : p.classes) a.classes[c->name->ident] = c.get();
    };
    add(*a.program);
    for (const auto& m : a.program->modules) add(*m);
}

// 带继承链查找字段或方法
const FieldDecl* findField(const Analysis& a, std::string cls, const std::string& name)
{
    for (int depth = 0; depth < 32 && !cls.empty(); ++depth) {
        auto it = a.classes.find(cls);
        if (it == a.classes.end()) return nullptr;
        for (const auto& f : it->second->fields) if (f->name->ident == name) return f.get();
        auto base = classBases.find(cls);
        cls = base == classBases.end() ? "" : base->second;
    }
    return nullptr;
}

const MethodDecl* findMethod(const Analysis& a, std::string cls, const std::string& name)
{
    for (int depth = 0; depth < 32 && !cls.empty(); ++depth) {
        auto it = a.classes.find(cls);
        if (it == a.classes.end()) return nullptr;
        for (const auto& m : it->second->methods) if (m->name->ident == name) return m.get();
        auto base = classBases.find(cls);
        cls = base == classBases.end() ? "" : base->second;
    }
    return nullptr;
}

std::string location(int fileId, int line, int col)
{
    if (line <= 0 || fileId < 0) return "null";
    return "{\"file\":" + q(canonical(sourceFileName(fileId))) + ",\"line\":" + std::to_string(line) + ",\"col\":"
         + std::to_string(std::max(col, 1)) + "}";
}

// 一个被解析的名字：悬停文字与定义位置（JSON）
bool describeRef(const Analysis& a, const ASTNode* node, const IdentExpr*& nameNode, std::string& hover, std::string& def)
{
    def = "null";
    auto symbolInfo = [&](const SymbolInfo* s, const IdentExpr& ident) {
        if (!s) return false;
        if (s->kind == SymbolKind::Function && s->funcDef) {
            hover = funcSignature(*s->funcDef);
            def = location(s->funcDef->fileId, s->funcDef->lineno, s->funcDef->column);
            return true;
        }
        if (s->kind == SymbolKind::Function) {
            hover = "func " + ident.ident + "(...)" + returnText(s->returnType);
            return true;
        }
        // 类本身（类类型的变量也是 Class 种类：按名字区分）
        if (s->kind == SymbolKind::Class && shortName(s->name) == shortName(s->className)) {
            auto it = a.classes.find(s->className);
            const ClassDecl* cls = it == a.classes.end() ? nullptr : it->second;
            hover = std::string(cls && cls->isStruct ? "struct " : cls && cls->isUnion ? "union " : "class ") + shortName(s->className);
            if (cls) def = location(cls->fileId, cls->lineno, cls->column);
            return true;
        }
        if (s->kind == SymbolKind::Enum && !s->isConst) {
            hover = "enum " + shortName(s->className);
            return true;
        }
        if (s->kind == SymbolKind::Program) return false;
        const TypeInfo type = evaluateExprType(&ident);
        hover = std::string(s->isConst ? "const " : "let ") + ident.ident + ": " + describeType(type);
        if (s->hasConstValue && s->isConst) {
            if (!s->constStrValue.empty()) hover += " = " + q(s->constStrValue);
            else if (type.isFloat) hover += " = " + std::to_string(s->constFloatValue);
            else hover += " = " + std::to_string(s->constIntValue);
        }
        def = location(s->declFileId, s->declLine, s->declCol);
        return true;
    };
    if (auto* ident = dynamic_cast<const IdentExpr*>(node)) {
        nameNode = ident;
        return symbolInfo(ident->symbol, *ident);
    }
    if (auto* member = dynamic_cast<const MemberAccessExpr*>(node)) {
        nameNode = member->member.get();
        if (member->symbol) return symbolInfo(member->symbol, *member->member);
        const TypeInfo target = evaluateExprType(member->target.get());
        const TypeInfo type = evaluateExprType(member);
        hover = member->member->ident + ": " + describeType(type);
        if (const FieldDecl* f = findField(a, target.className, member->member->ident)) {
            hover = (f->isReadonly ? "readonly " : "let ") + shortName(target.className) + "." + f->name->ident + ": " + describeType(f->type);
            def = location(f->fileId, f->lineno, f->column);
        }
        return true;
    }
    if (auto* call = dynamic_cast<const MethodCallExpr*>(node)) {
        nameNode = call->method.get();
        if (call->function) return symbolInfo(call->function, *call->method);
        if (!call->target) return false;
        const TypeInfo target = evaluateExprType(call->target.get());
        if (const MethodDecl* m = findMethod(a, target.className, call->method->ident)) {
            hover = "func " + shortName(target.className) + "." + m->name->ident + paramsText(m->params.get()) + returnText(m->returnType);
            def = location(m->fileId, m->lineno, m->column);
        } else {
            hover = describeType(target) + "." + call->method->ident + "(...)" + returnText(evaluateExprType(call));
        }
        return true;
    }
    return false;
}

Analysis analyze(const std::string& path, const std::vector<fs::path>& includeDirs)
{
    Analysis a;
    a.mainFile = canonical(path);
    setDiagnosticSink([&a](const Diagnostic& d) { a.diagnostics.push_back(d); });
    gToolRefs = &a.refs;
    static SemanticAnalyzer* analyzer = new SemanticAnalyzer(); // 子进程退出时一起回收
    a.program = analyzeForTools(path, *analyzer, includeDirs);
    gToolRefs = nullptr;
    if (a.program) indexClasses(a);
    return a;
}

std::string symbolJson(const std::string& name, int kind, const ASTNode& node, const std::string& detail, const std::string& children = "")
{
    const int line = std::max(node.lineno, 1);
    const int endLine = std::max(node.endLine, line);
    return "{\"name\":" + q(name) + ",\"kind\":" + std::to_string(kind) + ",\"detail\":" + q(detail) + ",\"line\":"
         + std::to_string(line) + ",\"col\":" + std::to_string(std::max(node.column, 1)) + ",\"endLine\":"
         + std::to_string(endLine) + ",\"endCol\":" + std::to_string(std::max(node.endColumn, 1))
         + ",\"children\":[" + children + "]}";
}

// 分析结果：诊断、名字（悬停与定义）、文档符号
std::string analysisBundle(const std::string& path, const std::vector<fs::path>& includeDirs)
{
    Analysis a = analyze(path, includeDirs);
    std::string out = "{\"diagnostics\":[";
    bool first = true;
    for (const auto& d : a.diagnostics) {
        if (canonical(d.file) != a.mainFile) continue;
        out += (first ? "" : ",");
        first = false;
        out += "{\"line\":" + std::to_string(d.line) + ",\"col\":" + std::to_string(d.column) + ",\"endLine\":"
             + std::to_string(d.endLine) + ",\"endCol\":" + std::to_string(d.endColumn) + ",\"severity\":" + q(d.severity)
             + ",\"message\":" + q((d.category.empty() ? "" : "[" + d.category + "] ") + d.message) + "}";
    }
    out += "],\"refs\":[";
    first = true;
    if (a.program) {
        for (const ASTNode* node : a.refs) {
            const IdentExpr* name = nullptr;
            std::string hover, def;
            if (!describeRef(a, node, name, hover, def) || !name) continue;
            if (name->fileId != a.program->fileId || name->lineno <= 0) continue;
            const int endCol = name->endColumn >= name->column ? name->endColumn
                                                               : name->column + static_cast<int>(name->ident.size()) - 1;
            out += (first ? "" : ",");
            first = false;
            out += "{\"line\":" + std::to_string(name->lineno) + ",\"col\":" + std::to_string(name->column) + ",\"endCol\":"
                 + std::to_string(endCol) + ",\"hover\":" + q(hover) + ",\"def\":" + def + "}";
        }
    }
    out += "],\"symbols\":[";
    first = true;
    auto add = [&](const std::string& s) { out += (first ? "" : ",") + s; first = false; };
    if (a.program) {
        const Program& p = *a.program;
        for (const auto& f : p.functions) {
            if (f->fileId == p.fileId && f->lineno > 0) add(symbolJson(shortName(f->name->ident), 12, *f, funcSignature(*f)));
        }
        for (const auto& c : p.classes) {
            if (c->fileId != p.fileId || c->lineno <= 0) continue;
            std::string children;
            for (const auto& fd : c->fields) {
                if (fd->lineno > 0) children += (children.empty() ? "" : ",") + symbolJson(fd->name->ident, 8, *fd, describeType(fd->type));
            }
            for (const auto& m : c->methods) {
                if (m->lineno > 0) {
                    children += (children.empty() ? "" : ",")
                              + symbolJson(m->name->ident, 6, *m, paramsText(m->params.get()) + returnText(m->returnType));
                }
            }
            add(symbolJson(shortName(c->name->ident), c->isStruct || c->isUnion ? 23 : 5, *c, c->isStruct ? "struct" : c->isUnion ? "union" : "class", children));
        }
        for (const auto& e : p.enums) {
            if (e->fileId == p.fileId && e->lineno > 0) add(symbolJson(shortName(e->name), 10, *e, "enum"));
        }
        for (const auto& i : p.interfaces) {
            if (i->fileId == p.fileId && i->lineno > 0) add(symbolJson(shortName(i->name), 11, *i, "interface"));
        }
        for (const auto& c : p.constDecls) {
            if (c->fileId == p.fileId && c->lineno > 0) add(symbolJson(c->name->ident, 14, *c, "const"));
        }
    }
    return out + "]}";
}

const char* const kKeywords[] = { "func", "let", "const", "readonly", "pub", "import", "class", "struct", "union", "enum",
                                  "interface", "extends", "implements", "operator", "override", "if", "else", "while",
                                  "for", "in", "match", "case", "default", "select", "return", "break", "continue",
                                  "defer", "try", "spawn", "new", "delete", "weak", "this", "super", "nil", "true",
                                  "false", "unsafe", "extern", "int", "i8", "i16", "i32", "i64", "u8", "u16", "u32",
                                  "u64", "isize", "usize", "bool", "byte", "float", "f32", "f64", "string", "void",
                                  "vector", "map", "deque", "queue", "channel", "span", "println", "print", "eprintln" };

// 补全：targetLine/targetCol（从 1 开始，按字节）是点号前的名字；为 0 时补全关键字与顶层名字
std::string completionItems(const std::string& path, const std::vector<fs::path>& includeDirs, int targetLine, int targetCol)
{
    Analysis a = analyze(path, includeDirs);
    std::vector<std::pair<std::string, int>> items; // 名字，CompletionItemKind
    std::set<std::string> seen;
    auto item = [&](const std::string& name, int kind) {
        if (!name.empty() && !name.starts_with("__") && seen.insert(name).second) items.push_back({ name, kind });
    };
    auto symbolKind = [](const SymbolInfo* s) {
        if (!s) return 6;
        switch (s->kind) {
        case SymbolKind::Function: return 3;
        case SymbolKind::Class: return 7;
        case SymbolKind::Enum: return s->isConst ? 20 : 13;
        default: return s->isConst ? 21 : 6;
        }
    };
    if (a.program && a.program->scope) {
        Scope* scope = a.program->scope;
        if (targetLine > 0) {
            // 点号前的名字：模块名，或者某个值
            std::string targetName;
            for (const ASTNode* node : a.refs) {
                auto* ident = dynamic_cast<const IdentExpr*>(node);
                if (!ident || ident->fileId != a.program->fileId || ident->lineno != targetLine) continue;
                const int end = ident->column + static_cast<int>(ident->ident.size()) - 1;
                if (targetCol < ident->column || targetCol > end) continue;
                targetName = ident->ident;
                if (ident->symbol && ident->symbol->kind != SymbolKind::Program) {
                    const TypeInfo type = evaluateExprType(ident);
                    std::string cls = type.className;
                    for (int depth = 0; depth < 32 && !cls.empty(); ++depth) {
                        auto it = a.classes.find(cls);
                        if (it == a.classes.end()) break;
                        for (const auto& f : it->second->fields) item(f->name->ident, 5);
                        for (const auto& m : it->second->methods) item(m->name->ident, 2);
                        auto base = classBases.find(cls);
                        cls = base == classBases.end() ? "" : base->second;
                    }
                    for (const auto& name : builtinMethodNames(type)) item(name, 2);
                }
                break;
            }
            if (items.empty()) {
                // 模块成员："模块名.成员" 形式的名字
                if (targetName.empty()) {
                    // 模块名不会作为 IdentExpr 记录：直接按文本取名字（由父进程放在 VLANG_LSP_TARGET）
                    if (const char* t = std::getenv("VLANG_LSP_TARGET")) targetName = t;
                }
                const std::string prefix = targetName + ".";
                for (const auto& name : scope->visibleNames()) {
                    if (name.starts_with(prefix) && name.find('.', prefix.size()) == std::string::npos) {
                        item(name.substr(prefix.size()), symbolKind(scope->lookup(name)));
                    }
                }
            }
        } else {
            for (const auto& name : scope->visibleNames()) {
                if (name.find('.') == std::string::npos) item(name, symbolKind(scope->lookup(name)));
            }
        }
    }
    if (targetLine == 0) for (const char* k : kKeywords) item(k, 14);
    std::string out = "{\"items\":[";
    for (size_t i = 0; i < items.size(); ++i) {
        out += (i ? "," : "") + std::string("{\"label\":") + q(items[i].first) + ",\"kind\":" + std::to_string(items[i].second) + "}";
    }
    return out + "]}";
}

// 在子进程中运行 work，返回它的输出（失败时为空）
std::string inChild(const std::function<std::string()>& work)
{
    int fds[2];
    if (pipe(fds) != 0) return "";
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return "";
    }
    if (pid == 0) {
        close(fds[0]);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO); // 前端（如 flex 的默认动作）写到 stdout 也不会破坏协议
            dup2(devnull, STDERR_FILENO);
        }
        const std::string result = work();
        size_t off = 0;
        while (off < result.size()) {
            ssize_t n = write(fds[1], result.data() + off, result.size() - off);
            if (n <= 0) break;
            off += static_cast<size_t>(n);
        }
        _exit(0);
    }
    close(fds[1]);
    std::string out;
    char buf[65536];
    const int timeoutMs = 20000;
    while (true) {
        pollfd p{ fds[0], POLLIN, 0 };
        int r = poll(&p, 1, timeoutMs);
        if (r <= 0) { kill(pid, SIGKILL); out.clear(); break; }
        ssize_t n = read(fds[0], buf, sizeof buf);
        if (n <= 0) break;
        out.append(buf, static_cast<size_t>(n));
    }
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return "";
    return out;
}

// ===== 服务器 =====

std::string uriToPath(const std::string& uri)
{
    std::string s = uri.starts_with("file://") ? uri.substr(7) : uri;
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            out += static_cast<char>(std::strtol(s.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

std::string pathToUri(const std::string& path)
{
    std::string out = "file://";
    for (unsigned char c : path) {
        if (std::isalnum(c) || std::strchr("/-_.~", c)) out += static_cast<char>(c);
        else {
            char buf[4];
            snprintf(buf, sizeof buf, "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

struct Document {
    std::string uri, path, text;
    std::vector<std::string> lines;
    bool dirty = true;
    Json bundle;
};

struct Server {
    std::map<std::string, Document> docs;
    std::vector<fs::path> includeDirs;
    bool utf8 = false; // 客户端支持时按 UTF-8 计列，否则按 UTF-16
    bool shutdown = false;
    std::string version;

    void send(const std::string& body)
    {
        std::cout << "Content-Length: " << body.size() << "\r\n\r\n" << body;
        std::cout.flush();
    }
    void reply(const Json& id, const std::string& result) { send("{\"jsonrpc\":\"2.0\",\"id\":" + dump(id) + ",\"result\":" + result + "}"); }
    void replyError(const Json& id, int code, const std::string& msg)
    {
        send("{\"jsonrpc\":\"2.0\",\"id\":" + dump(id) + ",\"error\":{\"code\":" + std::to_string(code) + ",\"message\":" + q(msg) + "}}");
    }
    void notify(const std::string& method, const std::string& params)
    {
        send("{\"jsonrpc\":\"2.0\",\"method\":" + q(method) + ",\"params\":" + params + "}");
    }

    static std::vector<std::string> splitLines(const std::string& text)
    {
        std::vector<std::string> lines;
        std::string line;
        for (char c : text) {
            if (c == '\n') {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                lines.push_back(line);
                line.clear();
            } else {
                line += c;
            }
        }
        lines.push_back(line);
        return lines;
    }

    // 列号换算：编译器的列从 1 开始、按字节；LSP 的列从 0 开始，按 UTF-16（或 UTF-8）
    int toClient(const Document& d, int line, int byteCol) const
    {
        if (line < 1 || line > static_cast<int>(d.lines.size())) return std::max(byteCol - 1, 0);
        const std::string& s = d.lines[line - 1];
        const size_t bytes = std::min(static_cast<size_t>(std::max(byteCol - 1, 0)), s.size());
        if (utf8) return static_cast<int>(bytes);
        int units = 0;
        for (size_t i = 0; i < bytes;) {
            unsigned char c = static_cast<unsigned char>(s[i]);
            int len = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
            units += len == 4 ? 2 : 1;
            i += static_cast<size_t>(len);
        }
        return units;
    }
    int toByteCol(const Document& d, int line0, int character) const
    {
        if (line0 < 0 || line0 >= static_cast<int>(d.lines.size())) return character + 1;
        const std::string& s = d.lines[line0];
        if (utf8) return std::min(character, static_cast<int>(s.size())) + 1;
        int units = 0;
        size_t i = 0;
        while (i < s.size() && units < character) {
            unsigned char c = static_cast<unsigned char>(s[i]);
            int len = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
            units += len == 4 ? 2 : 1;
            i += static_cast<size_t>(len);
        }
        return static_cast<int>(i) + 1;
    }
    std::string range(const Document& d, int line, int col, int endLine, int endColInclusive) const
    {
        if (endLine < line || (endLine == line && endColInclusive < col)) {
            endLine = line;
            endColInclusive = col;
        }
        return "{\"start\":{\"line\":" + std::to_string(std::max(line - 1, 0)) + ",\"character\":" + std::to_string(toClient(d, line, col))
             + "},\"end\":{\"line\":" + std::to_string(std::max(endLine - 1, 0)) + ",\"character\":"
             + std::to_string(toClient(d, endLine, endColInclusive + 1)) + "}}";
    }

    void setOverlays()
    {
        gSourceOverlay.clear();
        for (const auto& [uri, d] : docs) gSourceOverlay[canonical(d.path)] = d.text;
    }

    void analyzeDoc(Document& d)
    {
        setOverlays();
        const std::string path = d.path;
        const auto dirs = includeDirs;
        std::string out = inChild([&] { return analysisBundle(path, dirs); });
        bool ok = false;
        Json bundle = parseJson(out, &ok);
        d.dirty = false;
        if (!ok || bundle.type != Json::Object) {
            d.bundle = Json();
            notify("window/logMessage", "{\"type\":2,\"message\":" + q("vlangc: 分析失败：" + d.path) + "}");
            return;
        }
        d.bundle = bundle;
        std::string diags = "[";
        bool first = true;
        for (const auto& diag : bundle["diagnostics"].arr) {
            const std::string& sev = diag["severity"].asString();
            const int severity = sev == "error" ? 1 : sev == "warning" ? 2 : 3;
            diags += (first ? "" : ",");
            first = false;
            diags += "{\"range\":" + range(d, diag["line"].asInt(1), diag["col"].asInt(1), diag["endLine"].asInt(), diag["endCol"].asInt())
                   + ",\"severity\":" + std::to_string(severity) + ",\"source\":\"vlangc\",\"message\":" + q(diag["message"].asString()) + "}";
        }
        notify("textDocument/publishDiagnostics", "{\"uri\":" + q(d.uri) + ",\"diagnostics\":" + diags + "]}");
    }

    Document* doc(const Json& params)
    {
        auto it = docs.find(params["textDocument"]["uri"].asString());
        if (it == docs.end()) return nullptr;
        if (it->second.dirty) analyzeDoc(it->second);
        return &it->second;
    }

    // 光标所在的名字
    const Json* refAt(Document& d, const Json& params)
    {
        const int line = params["position"]["line"].asInt() + 1;
        const int col = toByteCol(d, line - 1, params["position"]["character"].asInt());
        const Json* best = nullptr;
        for (const auto& r : d.bundle["refs"].arr) {
            if (r["line"].asInt() != line || col < r["col"].asInt() || col > r["endCol"].asInt() + 1) continue;
            if (!best || r["endCol"].asInt() - r["col"].asInt() < (*best)["endCol"].asInt() - (*best)["col"].asInt()) best = &r;
        }
        return best;
    }

    std::string symbols(const Document& d, const Json& list)
    {
        std::string out = "[";
        for (size_t i = 0; i < list.arr.size(); ++i) {
            const Json& s = list.arr[i];
            const int line = s["line"].asInt(1), col = s["col"].asInt(1);
            int endLine = s["endLine"].asInt(line), endCol = s["endCol"].asInt(col);
            if (endLine == line && endCol < col) endCol = col;
            const std::string r = range(d, line, col, endLine, endCol);
            const std::string sel = range(d, line, col, line, col);
            out += (i ? "," : "") + std::string("{\"name\":") + q(s["name"].asString()) + ",\"detail\":" + q(s["detail"].asString())
                 + ",\"kind\":" + std::to_string(s["kind"].asInt(12)) + ",\"range\":" + r + ",\"selectionRange\":" + sel
                 + ",\"children\":" + symbols(d, s["children"]) + "}";
        }
        return out + "]";
    }

    void handle(const Json& msg)
    {
        const std::string& method = msg["method"].asString();
        const Json& id = msg["id"];
        const Json& params = msg["params"];
        const bool isRequest = id.type != Json::Null;
        if (method == "initialize") {
            for (const auto& enc : params["capabilities"]["general"]["positionEncodings"].arr) {
                if (enc.asString() == "utf-8") utf8 = true;
            }
            for (const auto& dir : params["initializationOptions"]["includeDirs"].arr) includeDirs.push_back(dir.asString());
            reply(id, std::string("{\"capabilities\":{\"positionEncoding\":") + (utf8 ? "\"utf-8\"" : "\"utf-16\"")
                          + ",\"textDocumentSync\":{\"openClose\":true,\"change\":1,\"save\":{\"includeText\":false}},"
                            "\"hoverProvider\":true,\"definitionProvider\":true,\"documentSymbolProvider\":true,"
                            "\"completionProvider\":{\"triggerCharacters\":[\".\"]}},"
                            "\"serverInfo\":{\"name\":\"vlangc\",\"version\":" + q(version) + "}}");
        } else if (method == "shutdown") {
            shutdown = true;
            reply(id, "null");
        } else if (method == "exit") {
            std::exit(shutdown ? 0 : 1);
        } else if (method == "textDocument/didOpen") {
            const Json& td = params["textDocument"];
            Document d;
            d.uri = td["uri"].asString();
            d.path = uriToPath(d.uri);
            d.text = td["text"].asString();
            d.lines = splitLines(d.text);
            docs[d.uri] = d;
        } else if (method == "textDocument/didChange") {
            auto it = docs.find(params["textDocument"]["uri"].asString());
            if (it != docs.end() && !params["contentChanges"].arr.empty()) {
                it->second.text = params["contentChanges"].arr.back()["text"].asString();
                it->second.lines = splitLines(it->second.text);
                it->second.dirty = true;
            }
        } else if (method == "textDocument/didSave") {
            // 保存后其他打开的文件（导入了它）也重新分析
            for (auto& [uri, d] : docs) d.dirty = true;
        } else if (method == "textDocument/didClose") {
            const std::string uri = params["textDocument"]["uri"].asString();
            docs.erase(uri);
            notify("textDocument/publishDiagnostics", "{\"uri\":" + q(uri) + ",\"diagnostics\":[]}");
        } else if (method == "textDocument/hover") {
            Document* d = doc(params);
            const Json* r = d ? refAt(*d, params) : nullptr;
            if (!r) return reply(id, "null");
            reply(id, "{\"contents\":{\"kind\":\"markdown\",\"value\":" + q("```vlang\n" + (*r)["hover"].asString() + "\n```") + "},\"range\":"
                          + range(*d, (*r)["line"].asInt(), (*r)["col"].asInt(), (*r)["line"].asInt(), (*r)["endCol"].asInt()) + "}");
        } else if (method == "textDocument/definition") {
            Document* d = doc(params);
            const Json* r = d ? refAt(*d, params) : nullptr;
            if (!r || (*r)["def"].type != Json::Object) return reply(id, "null");
            const Json& def = (*r)["def"];
            const std::string file = def["file"].asString();
            // 目标文件的列换算需要它的文本
            Document target;
            auto open = std::find_if(docs.begin(), docs.end(), [&](const auto& kv) { return canonical(kv.second.path) == file; });
            if (open != docs.end()) target = open->second;
            else if (FILE* f = fopen(file.c_str(), "rb")) {
                std::string text;
                char buf[65536];
                size_t n;
                while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
                fclose(f);
                target.lines = splitLines(text);
            }
            const int line = def["line"].asInt(1), col = def["col"].asInt(1);
            reply(id, "{\"uri\":" + q(pathToUri(file)) + ",\"range\":" + range(target, line, col, line, col) + "}");
        } else if (method == "textDocument/documentSymbol") {
            Document* d = doc(params);
            reply(id, d ? symbols(*d, d->bundle["symbols"]) : "[]");
        } else if (method == "textDocument/completion") {
            auto it = docs.find(params["textDocument"]["uri"].asString());
            if (it == docs.end()) return reply(id, "[]");
            reply(id, complete(it->second, params));
        } else if (isRequest) {
            replyError(id, -32601, "不支持的请求：" + method);
        }
    }

    std::string complete(Document& d, const Json& params)
    {
        const int line0 = params["position"]["line"].asInt();
        const int col = toByteCol(d, line0, params["position"]["character"].asInt()); // 光标（从 1 开始）
        if (line0 < 0 || line0 >= static_cast<int>(d.lines.size())) return "[]";
        const std::string& lineText = d.lines[line0];
        const std::string before = lineText.substr(0, std::min(static_cast<size_t>(col - 1), lineText.size()));
        // 光标前：名字片段，以及它前面的 "目标."
        size_t start = before.size();
        while (start > 0 && (std::isalnum(static_cast<unsigned char>(before[start - 1])) || before[start - 1] == '_')) --start;
        int targetLine = 0, targetCol = 0;
        std::string targetName;
        Document edited = d;
        if (start > 0 && before[start - 1] == '.') {
            size_t t = start - 1;
            while (t > 0 && (std::isalnum(static_cast<unsigned char>(before[t - 1])) || before[t - 1] == '_')) --t;
            targetName = before.substr(t, start - 1 - t);
            targetLine = line0 + 1;
            targetCol = static_cast<int>(t) + 1;
            // 去掉还没写完的 ".片段"，让这一行能通过语法分析
            std::string fixed = lineText.substr(0, start - 1) + lineText.substr(before.size());
            edited.lines[line0] = fixed;
            std::string text;
            for (size_t i = 0; i < edited.lines.size(); ++i) text += edited.lines[i] + (i + 1 < edited.lines.size() ? "\n" : "");
            edited.text = text;
        }
        auto saved = docs[d.uri].text;
        docs[d.uri].text = edited.text;
        setOverlays();
        docs[d.uri].text = saved;
        const std::string path = d.path;
        const auto dirs = includeDirs;
        if (!targetName.empty()) setenv("VLANG_LSP_TARGET", targetName.c_str(), 1);
        std::string out = inChild([&] { return completionItems(path, dirs, targetLine, targetCol); });
        unsetenv("VLANG_LSP_TARGET");
        bool ok = false;
        Json result = parseJson(out, &ok);
        std::string items = "[";
        bool first = true;
        for (const auto& it : result["items"].arr) {
            items += (first ? "" : ",") + std::string("{\"label\":") + q(it["label"].asString()) + ",\"kind\":" + std::to_string(it["kind"].asInt(6)) + "}";
            first = false;
        }
        return "{\"isIncomplete\":false,\"items\":" + items + "]}";
    }
};

// 读一条消息；没有更多输入时返回 false
bool readMessage(std::string& body)
{
    size_t length = 0;
    std::string line;
    bool any = false;
    while (std::getline(std::cin, line)) {
        any = true;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) break;
        if (line.rfind("Content-Length:", 0) == 0) length = std::strtoul(line.c_str() + 15, nullptr, 10);
    }
    if (!any || length == 0) return false;
    body.assign(length, '\0');
    std::cin.read(body.data(), static_cast<std::streamsize>(length));
    return static_cast<size_t>(std::cin.gcount()) == length;
}

bool inputPending()
{
    if (std::cin.rdbuf()->in_avail() > 0) return true;
    pollfd p{ STDIN_FILENO, POLLIN, 0 };
    return poll(&p, 1, 0) > 0;
}

} // namespace

int runLanguageServer(const std::vector<std::string>& args, const std::string& version)
{
    signal(SIGPIPE, SIG_IGN);
    std::ios::sync_with_stdio(false);
    Server server;
    server.version = version;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "-I" && i + 1 < args.size()) server.includeDirs.push_back(args[++i]);
        else if (args[i].starts_with("-I")) server.includeDirs.push_back(args[i].substr(2));
    }
    std::string body;
    while (readMessage(body)) {
        bool ok = false;
        Json msg = parseJson(body, &ok);
        if (!ok) continue;
        server.handle(msg);
        // 输入暂时没有了才分析改动过的文件：连续输入时只分析最后一次
        if (!inputPending()) {
            for (auto& [uri, d] : server.docs) {
                if (d.dirty) server.analyzeDoc(d);
            }
        }
    }
    return server.shutdown ? 0 : 1;
}
