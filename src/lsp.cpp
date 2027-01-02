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
                                  "defer", "try", "spawn", "async", "await", "new", "delete", "weak", "this", "super", "nil", "true",
                                  "false", "unsafe", "extern", "int", "i8", "i16", "i32", "i64", "u8", "u16", "u32",
                                  "u64", "isize", "usize", "bool", "byte", "float", "f32", "f64", "string", "void",
                                  "vector", "map", "deque", "queue", "channel", "span", "simd", "println", "print", "eprintln" };

// ===== 补全 =====

// 声明前紧挨着的 // 注释：补全与签名提示里的说明
std::string leadingComment(int fileId, int line)
{
    if (fileId < 0 || line <= 1) return "";
    static std::map<std::string, std::vector<std::string>> cache;
    const std::string file = sourceFileName(fileId);
    auto it = cache.find(file);
    if (it == cache.end()) {
        std::string text;
        if (auto o = gSourceOverlay.find(canonical(file)); o != gSourceOverlay.end()) {
            text = o->second;
        } else if (FILE* fp = fopen(file.c_str(), "rb")) {
            char buf[65536];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, fp)) > 0) text.append(buf, n);
            fclose(fp);
        }
        std::vector<std::string> lines;
        std::stringstream in(text);
        for (std::string l; std::getline(in, l);) lines.push_back(l);
        it = cache.emplace(file, std::move(lines)).first;
    }
    const auto& lines = it->second;
    std::vector<std::string> out;
    for (int i = line - 2; i >= 0 && i < static_cast<int>(lines.size()); --i) {
        size_t p = lines[i].find_first_not_of(" \t");
        if (p == std::string::npos || lines[i].compare(p, 2, "//") != 0) break;
        std::string c = lines[i].substr(p + 2);
        if (!c.empty() && c[0] == ' ') c.erase(0, 1);
        out.insert(out.begin(), c);
    }
    std::string doc;
    for (const auto& l : out) doc += (doc.empty() ? "" : "\n") + l;
    return doc;
}

struct CompletionItem {
    std::string label;
    int kind = 6; // CompletionItemKind
    std::string detail, doc;
    std::vector<std::string> params; // 函数：每个参数的文字，用于签名提示
};

std::string itemJson(const CompletionItem& it)
{
    std::string params;
    for (const auto& p : it.params) params += (params.empty() ? "" : ",") + q(p);
    return "{\"label\":" + q(it.label) + ",\"kind\":" + std::to_string(it.kind) + ",\"detail\":" + q(it.detail)
         + ",\"doc\":" + q(it.doc) + ",\"params\":[" + params + "]}";
}

std::vector<std::string> paramTexts(const ParamList* params)
{
    std::vector<std::string> out;
    if (params) {
        for (const auto& p : params->params) out.push_back(p->ident + ": " + describeType(p->type));
    }
    return out;
}

std::string joinParams(const std::vector<std::string>& params)
{
    std::string text;
    for (const auto& p : params) text += (text.empty() ? "" : ", ") + p;
    return "(" + text + ")";
}

// 一个名字（作用域里的符号）作为补全项
CompletionItem symbolItem(const Analysis& a, const std::string& label, const SymbolInfo* s)
{
    CompletionItem it;
    it.label = label;
    if (!s) return it;
    if (s->kind == SymbolKind::Function) {
        it.kind = 3;
        if (s->funcDef) {
            it.params = paramTexts(s->funcDef->params.get());
            it.detail = "func " + label + joinParams(it.params) + returnText(s->funcDef->returnType);
            it.doc = leadingComment(s->funcDef->fileId, s->funcDef->lineno);
        } else {
            for (size_t i = 0; i < s->paramTypes.size(); ++i) {
                const std::string type = describeType(s->paramTypes[i]);
                it.params.push_back(i < s->paramNames.size() ? s->paramNames[i] + ": " + type : type);
            }
            it.detail = "func " + label + joinParams(it.params) + (s->isVariadic ? " ..." : "") + returnText(s->returnType);
        }
        return it;
    }
    if (s->kind == SymbolKind::Class && s->className == s->name) {
        auto c = a.classes.find(s->className);
        const ClassDecl* cls = c == a.classes.end() ? nullptr : c->second;
        it.kind = cls && (cls->isStruct || cls->isUnion) ? 22 : 7;
        it.detail = std::string(cls && cls->isStruct ? "struct " : cls && cls->isUnion ? "union " : "class ") + label;
        if (cls) it.doc = leadingComment(cls->fileId, cls->lineno);
        return it;
    }
    if (s->kind == SymbolKind::Enum && !s->isConst) {
        it.kind = 13;
        it.detail = "enum " + label;
        return it;
    }
    if (s->kind == SymbolKind::Program) {
        it.kind = 9;
        it.detail = "import " + label;
        return it;
    }
    it.kind = s->isConst ? 21 : 6;
    it.detail = std::string(s->isConst ? "const " : "let ") + label + ": " + describeType(typeInfoFromSymbol(s));
    if (s->declLine > 0) it.doc = leadingComment(s->declFileId, s->declLine);
    return it;
}

// 补全：源码里光标处已放好 __lsp_hole 或 "目标.__lsp_member"（见 LspProbe）。
// 输出 {"hit": 语义分析是否走到了占位名字, "items": [...]}；没走到（例如语法错误）时由调用方换一种修补再试
std::string completionItems(const std::string& path, const std::vector<fs::path>& includeDirs)
{
    LspProbe probe;
    gLspProbe = &probe;
    Analysis a = analyze(path, includeDirs);
    gLspProbe = nullptr;
    std::vector<CompletionItem> items;
    std::set<std::string> seen;
    auto add = [&](CompletionItem it) {
        if (!it.label.empty() && !it.label.starts_with("__") && seen.insert(it.label).second) items.push_back(std::move(it));
    };
    if (probe.hit && probe.scope) {
        Scope* scope = probe.scope;
        if (!probe.module.empty()) {
            // 模块成员："模块名.成员" 形式的名字；枚举的成员
            const std::string prefix = probe.module + ".";
            for (const auto& name : scope->visibleNames()) {
                if (name.starts_with(prefix) && name.find('.', prefix.size()) == std::string::npos) {
                    add(symbolItem(a, name.substr(prefix.size()), scope->lookup(name)));
                }
            }
        } else if (probe.target) {
            const TypeInfo type = evaluateExprType(probe.target);
            auto* targetIdent = dynamic_cast<const IdentExpr*>(probe.target);
            const SymbolInfo* targetSym = targetIdent ? targetIdent->symbol : nullptr;
            if (targetSym && targetSym->kind == SymbolKind::Enum && !targetSym->isConst) {
                auto addEnum = [&](const Program& p) {
                    for (const auto& e : p.enums) {
                        if (e->name != targetSym->className && shortName(e->name) != targetSym->className) continue;
                        for (const auto& v : e->variants) {
                            CompletionItem it;
                            it.label = v.name;
                            it.kind = 20;
                            it.detail = targetSym->className + "." + v.name;
                            add(it);
                        }
                    }
                };
                if (a.program) {
                    addEnum(*a.program);
                    for (const auto& m : a.program->modules) addEnum(*m);
                }
            }
            std::string cls = type.className;
            for (int depth = 0; depth < 32 && !cls.empty() && type.kind == SymbolKind::Class; ++depth) {
                auto it = a.classes.find(cls);
                if (it == a.classes.end()) break;
                for (const auto& fd : it->second->fields) {
                    CompletionItem item;
                    item.label = fd->name->ident;
                    item.kind = 5;
                    item.detail = "let " + item.label + ": " + describeType(fd->type);
                    item.doc = leadingComment(fd->fileId, fd->lineno);
                    add(item);
                }
                for (const auto& m : it->second->methods) {
                    CompletionItem item;
                    item.label = m->name->ident;
                    item.kind = 2;
                    item.params = paramTexts(m->params.get());
                    item.detail = "func " + shortName(cls) + "." + item.label + joinParams(item.params) + returnText(m->returnType);
                    item.doc = leadingComment(m->fileId, m->lineno);
                    add(item);
                }
                auto base = classBases.find(cls);
                cls = base == classBases.end() ? "" : base->second;
            }
            for (const auto& name : builtinMethodNames(type)) {
                CompletionItem item;
                item.label = name;
                item.kind = 2;
                item.detail = describeType(type) + "." + name;
                add(item);
            }
        } else {
            for (const auto& name : scope->visibleNames()) {
                if (name.find('.') == std::string::npos) add(symbolItem(a, name, scope->lookup(name)));
            }
            for (const char* k : kKeywords) {
                CompletionItem it;
                it.label = k;
                it.kind = 14;
                add(it);
            }
        }
    }
    std::string out = std::string("{\"hit\":") + (probe.hit ? "true" : "false") + ",\"items\":[";
    for (size_t i = 0; i < items.size(); ++i) out += (i ? "," : "") + itemJson(items[i]);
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

// ===== 轻量级 .vsl（Vitra Shader Language）分析器 =====

bool isVslPath(const std::string& s)
{
    return s.ends_with(".vsl");
}

struct VslEntry {
    const char* name;
    const char* signature;
    const char* doc;
    int compKind; // LSP CompletionItemKind
};

const VslEntry kVslEntries[] = {
    // Types
    { "f32", "type f32", "32-bit IEEE 754 floating-point scalar.", 14 },
    { "i32", "type i32", "32-bit signed integer scalar.", 14 },
    { "u32", "type u32", "32-bit unsigned integer scalar.", 14 },
    { "bool", "type bool", "Boolean scalar (`true` or `false`).", 14 },
    { "void", "type void", "Empty return type.", 14 },
    { "vec2", "type vec2", "2-component `f32` vector (`.xy`, `.rg`).", 14 },
    { "vec3", "type vec3", "3-component `f32` vector (`.xyz`, `.rgb`).", 14 },
    { "vec4", "type vec4", "4-component `f32` vector (`.xyzw`, `.rgba`).", 14 },
    { "ivec2", "type ivec2", "2-component `i32` vector (`.xy`, `.rg`).", 14 },
    { "ivec3", "type ivec3", "3-component `i32` vector (`.xyz`, `.rgb`).", 14 },
    { "ivec4", "type ivec4", "4-component `i32` vector (`.xyzw`, `.rgba`).", 14 },
    { "mat4", "type mat4", "4x4 `f32` matrix.", 14 },
    { "sampler2D", "type sampler2D", "2D texture sampler handle.", 14 },
    // Keywords
    { "func", "func <name>(...) -> <type>", "Declare a shader entry point or helper function.", 14 },
    { "let", "let <name>[: <type>] = <expr>", "Declare a local mutable variable.", 14 },
    { "const", "const <name>[: <type>] = <expr>", "Declare a compile-time constant.", 14 },
    { "return", "return [expr]", "Return from the current function.", 14 },
    { "if", "if <cond> { ... }", "Conditional branch.", 14 },
    { "else", "else { ... }", "Alternative branch of an `if` statement.", 14 },
    { "for", "for ... { ... }", "Loop statement.", 14 },
    { "while", "while <cond> { ... }", "Conditional loop statement.", 14 },
    { "break", "break", "Exit the innermost loop.", 14 },
    { "continue", "continue", "Continue to the next iteration of the innermost loop.", 14 },
    { "discard", "discard", "Discard the current fragment without writing outputs.", 14 },
    { "uniform", "uniform <name>: <type>", "Declare a shader uniform parameter.", 14 },
    { "texture", "texture <name>: sampler2D", "Declare a shader texture binding.", 14 },
    { "in", "in <name>: <type>", "Declare a shader stage input.", 14 },
    { "out", "out <name>: <type>", "Declare a shader stage output.", 14 },
    { "varying", "varying <name>: <type>", "Declare an interpolated inter-stage variable.", 14 },
    { "true", "true: bool", "Boolean literal `true`.", 14 },
    { "false", "false: bool", "Boolean literal `false`.", 14 },
    // Stage attributes
    { "@vertex", "@vertex", "Vertex shader stage entry point attribute.", 14 },
    { "@fragment", "@fragment", "Fragment shader stage entry point attribute.", 14 },
    { "@compute", "@compute", "Compute shader stage entry point attribute.", 14 },
    // Built-in variables
    { "vertex_index", "vertex_index: u32", "Built-in index of the current vertex in a vertex shader.", 6 },
    { "instance_index", "instance_index: u32", "Built-in index of the current instance in a vertex shader.", 6 },
    { "frag_coord", "frag_coord: vec4", "Built-in window-space fragment coordinates `(x, y, z, 1/w)`.", 6 },
    { "front_facing", "front_facing: bool", "Built-in flag indicating whether the fragment belongs to a front-facing primitive.", 6 },
    // Shader built-in functions
    { "dot", "func dot(x: vecN, y: vecN) -> f32", "Dot product of two vectors.", 3 },
    { "cross", "func cross(x: vec3, y: vec3) -> vec3", "Cross product of two 3D vectors.", 3 },
    { "normalize", "func normalize(v: vecN) -> vecN", "Unit-length vector in the same direction as `v`.", 3 },
    { "length", "func length(v: vecN) -> f32", "Euclidean length of vector `v`.", 3 },
    { "clamp", "func clamp(x: T, minVal: T, maxVal: T) -> T", "Constrain `x` to `[minVal, maxVal]`.", 3 },
    { "mix", "func mix(x: T, y: T, a: T | f32) -> T", "Linearly interpolate between `x` and `y` using factor `a`.", 3 },
    { "max", "func max(x: T, y: T) -> T", "Component-wise maximum of `x` and `y`.", 3 },
    { "min", "func min(x: T, y: T) -> T", "Component-wise minimum of `x` and `y`.", 3 },
    { "pow", "func pow(x: T, y: T) -> T", "Raise `x` to the power `y`.", 3 },
    { "sqrt", "func sqrt(x: T) -> T", "Square root of `x`.", 3 },
    { "abs", "func abs(x: T) -> T", "Absolute value of `x`.", 3 },
    { "sin", "func sin(angle: T) -> T", "Sine of `angle` (in radians).", 3 },
    { "cos", "func cos(angle: T) -> T", "Cosine of `angle` (in radians).", 3 },
    { "floor", "func floor(x: T) -> T", "Largest integer value less than or equal to `x`.", 3 },
    { "fract", "func fract(x: T) -> T", "Fractional part `x - floor(x)`.", 3 },
    { "reflect", "func reflect(I: vecN, N: vecN) -> vecN", "Reflection direction for incident vector `I` and surface normal `N`.", 3 },
    { "smoothstep", "func smoothstep(edge0: T, edge1: T, x: T) -> T", "Smooth Hermite interpolation between `0` and `1`.", 3 },
    { "sample", "func sample(tex: sampler2D, uv: vec2) -> vec4", "Sample a 2D texture at coordinates `uv`.", 3 },
};

const char* const kVslSwizzles[] = {
    "x", "y", "z", "w", "xy", "xyz", "xyzw",
    "r", "g", "b", "a", "rg", "rgb", "rgba"
};

const VslEntry* findVslEntry(const std::string& name)
{
    for (const auto& e : kVslEntries) {
        if (name == e.name) return &e;
    }
    return nullptr;
}

enum class VslTokKind { Ident, Attribute, Number, String, Punct };

struct VslToken {
    VslTokKind kind;
    std::string text;
    int line;
    int col;
    int endCol;
};

struct VslDiag {
    int line;
    int col;
    int endLine;
    int endCol;
    std::string severity;
    std::string message;
};

struct VslSymbol {
    std::string name;
    std::string detail;
    std::string hoverSig;
    int kind;     // LSP SymbolKind
    int compKind; // LSP CompletionItemKind
    int line, col, endLine, endCol;
    int nameLine, nameCol, nameEndCol;
    bool topLevel = true;
};

struct VslAnalysis {
    std::vector<VslToken> tokens;
    std::vector<VslDiag> diagnostics;
    std::vector<VslSymbol> symbols;
};

bool isVslTopDeclKeyword(const std::string& s)
{
    return s == "uniform" || s == "texture" || s == "in" || s == "out" || s == "varying" || s == "const";
}

bool isVslStageAttr(const std::string& s)
{
    return s == "@vertex" || s == "@fragment" || s == "@compute";
}

VslAnalysis analyzeVsl(const std::vector<std::string>& lines)
{
    VslAnalysis a;
    auto uc = [](char c) { return static_cast<unsigned char>(c); };

    struct OpenDelim {
        char ch;
        int line;
        int col;
        size_t tokIdx;
    };
    std::vector<OpenDelim> stack;
    std::map<size_t, size_t> matchingClose;
    bool inBlockComment = false;
    int commentLine = 1, commentCol = 1;

    for (size_t li = 0; li < lines.size(); ++li) {
        const int lineNo = static_cast<int>(li) + 1;
        const std::string& s = lines[li];
        size_t i = 0;
        while (i < s.size()) {
            if (inBlockComment) {
                if (s[i] == '*' && i + 1 < s.size() && s[i + 1] == '/') {
                    inBlockComment = false;
                    i += 2;
                } else {
                    ++i;
                }
                continue;
            }
            if (std::isspace(uc(s[i]))) {
                ++i;
                continue;
            }
            if (s[i] == '/' && i + 1 < s.size() && s[i + 1] == '/') break;
            if (s[i] == '/' && i + 1 < s.size() && s[i + 1] == '*') {
                inBlockComment = true;
                commentLine = lineNo;
                commentCol = static_cast<int>(i) + 1;
                i += 2;
                continue;
            }
            if (s[i] == '*' && i + 1 < s.size() && s[i + 1] == '/') {
                a.diagnostics.push_back({ lineNo, static_cast<int>(i) + 1, lineNo, static_cast<int>(i) + 2,
                                          "error", "unexpected '*/' without matching '/*'" });
                i += 2;
                continue;
            }
            if (s[i] == '"') {
                const size_t start = i++;
                bool closed = false;
                while (i < s.size()) {
                    if (s[i] == '\\' && i + 1 < s.size()) {
                        i += 2;
                        continue;
                    }
                    if (s[i] == '"') {
                        closed = true;
                        ++i;
                        break;
                    }
                    ++i;
                }
                if (!closed) {
                    const int endCol = std::max(static_cast<int>(start) + 1, static_cast<int>(s.size()));
                    a.diagnostics.push_back({ lineNo, static_cast<int>(start) + 1, lineNo, endCol,
                                              "error", "unclosed string literal" });
                } else {
                    a.tokens.push_back({ VslTokKind::String, s.substr(start, i - start),
                                         lineNo, static_cast<int>(start) + 1, static_cast<int>(i) });
                }
                continue;
            }
            if (s[i] == '@' && i + 1 < s.size() && (std::isalpha(uc(s[i + 1])) || s[i + 1] == '_')) {
                const size_t start = i++;
                while (i < s.size() && (std::isalnum(uc(s[i])) || s[i] == '_')) ++i;
                a.tokens.push_back({ VslTokKind::Attribute, s.substr(start, i - start),
                                     lineNo, static_cast<int>(start) + 1, static_cast<int>(i) });
                continue;
            }
            if (std::isalpha(uc(s[i])) || s[i] == '_') {
                const size_t start = i++;
                while (i < s.size() && (std::isalnum(uc(s[i])) || s[i] == '_')) ++i;
                a.tokens.push_back({ VslTokKind::Ident, s.substr(start, i - start),
                                     lineNo, static_cast<int>(start) + 1, static_cast<int>(i) });
                continue;
            }
            if (std::isdigit(uc(s[i])) || (s[i] == '.' && i + 1 < s.size() && std::isdigit(uc(s[i + 1])))) {
                const size_t start = i;
                if (s[i] == '0' && i + 1 < s.size()
                    && (s[i + 1] == 'x' || s[i + 1] == 'X' || s[i + 1] == 'b' || s[i + 1] == 'B'
                        || s[i + 1] == 'o' || s[i + 1] == 'O')) {
                    i += 2;
                    while (i < s.size() && (std::isxdigit(uc(s[i])) || s[i] == '_')) ++i;
                } else {
                    while (i < s.size() && (std::isdigit(uc(s[i])) || s[i] == '_')) ++i;
                    if (i < s.size() && s[i] == '.') {
                        ++i;
                        while (i < s.size() && (std::isdigit(uc(s[i])) || s[i] == '_')) ++i;
                    }
                    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
                        const size_t expPos = i++;
                        if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
                        const size_t digStart = i;
                        while (i < s.size() && std::isdigit(uc(s[i]))) ++i;
                        if (i == digStart) i = expPos;
                    }
                }
                if (i < s.size() && (s[i] == 'f' || s[i] == 'F' || s[i] == 'u' || s[i] == 'U')) ++i;
                a.tokens.push_back({ VslTokKind::Number, s.substr(start, i - start),
                                     lineNo, static_cast<int>(start) + 1, static_cast<int>(i) });
                continue;
            }
            if (s[i] == '-' && i + 1 < s.size() && s[i + 1] == '>') {
                a.tokens.push_back({ VslTokKind::Punct, "->", lineNo, static_cast<int>(i) + 1, static_cast<int>(i) + 2 });
                i += 2;
                continue;
            }
            if (s[i] == '(' || s[i] == '[' || s[i] == '{') {
                const size_t tokIdx = a.tokens.size();
                a.tokens.push_back({ VslTokKind::Punct, std::string(1, s[i]),
                                     lineNo, static_cast<int>(i) + 1, static_cast<int>(i) + 1 });
                stack.push_back({ s[i], lineNo, static_cast<int>(i) + 1, tokIdx });
                ++i;
                continue;
            }
            if (s[i] == ')' || s[i] == ']' || s[i] == '}') {
                const char close = s[i];
                const char want = close == ')' ? '(' : close == ']' ? '[' : '{';
                const size_t tokIdx = a.tokens.size();
                a.tokens.push_back({ VslTokKind::Punct, std::string(1, close),
                                     lineNo, static_cast<int>(i) + 1, static_cast<int>(i) + 1 });
                if (stack.empty()) {
                    a.diagnostics.push_back({ lineNo, static_cast<int>(i) + 1, lineNo, static_cast<int>(i) + 1,
                                              "error", std::string("unexpected '") + close + "'" });
                } else if (stack.back().ch == want) {
                    matchingClose[stack.back().tokIdx] = tokIdx;
                    stack.pop_back();
                } else {
                    size_t matchIdx = stack.size();
                    for (size_t k = stack.size(); k > 0; --k) {
                        if (stack[k - 1].ch == want) {
                            matchIdx = k - 1;
                            break;
                        }
                    }
                    if (matchIdx < stack.size()) {
                        for (size_t j = stack.size(); j > matchIdx + 1; --j) {
                            const auto& u = stack[j - 1];
                            a.diagnostics.push_back({ u.line, u.col, u.line, u.col, "error",
                                                      std::string("unclosed '") + u.ch + "' before '" + close + "'" });
                        }
                        matchingClose[stack[matchIdx].tokIdx] = tokIdx;
                        stack.resize(matchIdx);
                    } else {
                        const char expected = stack.back().ch == '(' ? ')' : stack.back().ch == '[' ? ']' : '}';
                        a.diagnostics.push_back({ lineNo, static_cast<int>(i) + 1, lineNo, static_cast<int>(i) + 1, "error",
                                                  std::string("mismatched '") + close + "' (expected '" + expected + "')" });
                    }
                }
                ++i;
                continue;
            }
            a.tokens.push_back({ VslTokKind::Punct, std::string(1, s[i]),
                                 lineNo, static_cast<int>(i) + 1, static_cast<int>(i) + 1 });
            ++i;
        }
    }
    if (inBlockComment) {
        a.diagnostics.push_back({ commentLine, commentCol, commentLine, commentCol + 1,
                                  "error", "unclosed block comment" });
    }
    for (const auto& u : stack) {
        a.diagnostics.push_back({ u.line, u.col, u.line, u.col,
                                  "error", std::string("unclosed '") + u.ch + "'" });
    }

    // 计算每个 token 所在的花括号深度
    std::vector<int> braceDepth(a.tokens.size(), 0);
    int depth = 0;
    for (size_t i = 0; i < a.tokens.size(); ++i) {
        if (a.tokens[i].kind == VslTokKind::Punct && a.tokens[i].text == "}" && depth > 0) --depth;
        braceDepth[i] = depth;
        if (a.tokens[i].kind == VslTokKind::Punct && a.tokens[i].text == "{") ++depth;
    }

    auto formatRange = [&](size_t from, size_t to) {
        std::string out;
        for (size_t k = from; k <= to && k < a.tokens.size(); ++k) {
            const std::string& t = a.tokens[k].text;
            if (!out.empty()) {
                const std::string& prev = a.tokens[k - 1].text;
                const bool noSpace = prev == "(" || prev == "[" || prev == "." || t == ")" || t == "]"
                                  || t == "," || t == ":" || t == "." || t == "[";
                if (!noSpace) out += ' ';
            }
            out += t;
        }
        return out;
    };

    auto collectType = [&](size_t from, size_t& nextIdx) {
        std::string ty;
        size_t k = from;
        const int baseLine = k < a.tokens.size() ? a.tokens[k].line : 0;
        while (k < a.tokens.size()) {
            const auto& tk = a.tokens[k];
            if (tk.text == ";" || tk.text == "=" || tk.text == "{" || tk.text == "}" || tk.text == ",") break;
            if (k > from && tk.line != baseLine) break;
            if (tk.kind == VslTokKind::Attribute) break;
            if (k > from && (tk.text == "func" || isVslTopDeclKeyword(tk.text))) break;
            if (!ty.empty() && tk.text != "[" && tk.text != "]" && a.tokens[k - 1].text != "[") ty += ' ';
            ty += tk.text;
            ++k;
        }
        nextIdx = k;
        return ty;
    };

    auto extractParams = [&](size_t lparenIdx, size_t rparenIdx) {
        for (size_t k = lparenIdx + 1; k < rparenIdx; ++k) {
            if (a.tokens[k].kind != VslTokKind::Ident) continue;
            if (k + 1 < rparenIdx && a.tokens[k + 1].text == ":") {
                const auto& pt = a.tokens[k];
                size_t nextK = k + 2;
                std::string ptype;
                while (nextK < rparenIdx && a.tokens[nextK].text != "," && a.tokens[nextK].text != "=") {
                    if (!ptype.empty() && a.tokens[nextK].text != "[" && a.tokens[nextK].text != "]"
                        && a.tokens[nextK - 1].text != "[") ptype += ' ';
                    ptype += a.tokens[nextK].text;
                    ++nextK;
                }
                const std::string sig = pt.text + (ptype.empty() ? "" : ": " + ptype);
                a.symbols.push_back({ pt.text, ptype, sig, 13, 6,
                                      pt.line, pt.col, pt.line, pt.endCol,
                                      pt.line, pt.col, pt.endCol, false });
                k = nextK;
            }
        }
    };

    auto parseFuncDecl = [&](size_t funcStartIdx, size_t nameIdx, const std::string& attrPrefix,
                             int startLine, int startCol) -> size_t {
        const auto& nameTok = a.tokens[nameIdx];
        size_t j = nameIdx + 1;
        std::string paramsStr = "()";
        if (j < a.tokens.size() && a.tokens[j].text == "(") {
            auto it = matchingClose.find(j);
            if (it != matchingClose.end()) {
                paramsStr = formatRange(j, it->second);
                extractParams(j, it->second);
                j = it->second + 1;
            }
        }
        std::string retStr;
        if (j < a.tokens.size() && a.tokens[j].text == "->") {
            size_t nextJ = j + 1;
            const std::string rt = collectType(j + 1, nextJ);
            if (!rt.empty()) retStr = " -> " + rt;
            j = nextJ;
        }
        int endLine = nameTok.line, endCol = nameTok.endCol;
        if (j > funcStartIdx && j - 1 < a.tokens.size()) {
            endLine = a.tokens[j - 1].line;
            endCol = a.tokens[j - 1].endCol;
        }
        if (j < a.tokens.size() && a.tokens[j].text == "{") {
            auto it = matchingClose.find(j);
            if (it != matchingClose.end()) {
                endLine = a.tokens[it->second].line;
                endCol = a.tokens[it->second].endCol;
            } else {
                endLine = a.tokens[j].line;
                endCol = a.tokens[j].endCol;
            }
        }
        if (endLine < nameTok.line || (endLine == nameTok.line && endCol < nameTok.endCol)) {
            endLine = nameTok.line;
            endCol = nameTok.endCol;
        }
        const std::string sig = (attrPrefix.empty() ? "" : attrPrefix + " ") + "func " + nameTok.text + paramsStr + retStr;
        a.symbols.push_back({ nameTok.text, sig, sig, 12, 3,
                              startLine, startCol, endLine, endCol,
                              nameTok.line, nameTok.col, nameTok.endCol, true });
        return j;
    };

    std::string pendingAttr;
    int pendingAttrLine = 0, pendingAttrCol = 0;

    for (size_t i = 0; i < a.tokens.size();) {
        const auto& tok = a.tokens[i];
        if (braceDepth[i] == 0) {
            if (tok.kind == VslTokKind::Attribute && isVslStageAttr(tok.text)) {
                pendingAttr = tok.text;
                pendingAttrLine = tok.line;
                pendingAttrCol = tok.col;
                ++i;
                if (i < a.tokens.size() && a.tokens[i].text == "(") {
                    auto it = matchingClose.find(i);
                    if (it != matchingClose.end()) {
                        pendingAttr += formatRange(i, it->second);
                        i = it->second + 1;
                    }
                }
                continue;
            }
            if (tok.kind == VslTokKind::Ident && tok.text == "func"
                && i + 1 < a.tokens.size() && a.tokens[i + 1].kind == VslTokKind::Ident) {
                const int startLine = pendingAttr.empty() ? tok.line : pendingAttrLine;
                const int startCol = pendingAttr.empty() ? tok.col : pendingAttrCol;
                const std::string attr = pendingAttr;
                pendingAttr.clear();
                i = parseFuncDecl(i, i + 1, attr, startLine, startCol);
                continue;
            }
            if (!pendingAttr.empty() && tok.kind == VslTokKind::Ident && !isVslTopDeclKeyword(tok.text)
                && i + 1 < a.tokens.size() && a.tokens[i + 1].text == "(") {
                const std::string attr = pendingAttr;
                const int startLine = pendingAttrLine, startCol = pendingAttrCol;
                pendingAttr.clear();
                i = parseFuncDecl(i, i, attr, startLine, startCol);
                continue;
            }
            if (!pendingAttr.empty() && tok.kind == VslTokKind::Punct && tok.text == "{") {
                int endLine = tok.line, endCol = tok.endCol;
                auto it = matchingClose.find(i);
                if (it != matchingClose.end()) {
                    endLine = a.tokens[it->second].line;
                    endCol = a.tokens[it->second].endCol;
                }
                a.symbols.push_back({ pendingAttr, pendingAttr, pendingAttr, 12, 3,
                                      pendingAttrLine, pendingAttrCol, endLine, endCol,
                                      pendingAttrLine, pendingAttrCol,
                                      pendingAttrCol + static_cast<int>(pendingAttr.size()) - 1, true });
                pendingAttr.clear();
                ++i;
                continue;
            }
            if (tok.kind == VslTokKind::Ident && isVslTopDeclKeyword(tok.text)) {
                pendingAttr.clear();
                const std::string& kw = tok.text;
                size_t j = i + 1;
                if (j < a.tokens.size() && a.tokens[j].text == "(") {
                    auto it = matchingClose.find(j);
                    if (it != matchingClose.end()) j = it->second + 1;
                }
                if (j < a.tokens.size() && a.tokens[j].kind == VslTokKind::Ident) {
                    size_t nameIdx = j;
                    std::string typeStr;
                    bool isBlock = false;
                    size_t scanAfter = j + 1;
                    if (j + 1 < a.tokens.size() && a.tokens[j + 1].text == ":") {
                        typeStr = collectType(j + 2, scanAfter);
                    } else if (j + 1 < a.tokens.size() && a.tokens[j + 1].text == "=") {
                        scanAfter = j + 1;
                    } else if (j + 1 < a.tokens.size() && a.tokens[j + 1].kind == VslTokKind::Ident
                               && a.tokens[j + 1].line == a.tokens[j].line
                               && !isVslTopDeclKeyword(a.tokens[j + 1].text) && a.tokens[j + 1].text != "func") {
                        typeStr = a.tokens[j].text;
                        nameIdx = j + 1;
                        scanAfter = j + 2;
                    } else if (j + 1 < a.tokens.size() && a.tokens[j + 1].text == "{") {
                        isBlock = true;
                        scanAfter = j + 1;
                    } else if (kw == "texture") {
                        typeStr = "sampler2D";
                    }
                    const auto& nameTok = a.tokens[nameIdx];
                    int endLine = nameTok.line, endCol = nameTok.endCol;
                    size_t nextI = scanAfter;
                    if (isBlock) {
                        auto it = matchingClose.find(scanAfter);
                        if (it != matchingClose.end()) {
                            endLine = a.tokens[it->second].line;
                            endCol = a.tokens[it->second].endCol;
                        }
                    } else {
                        size_t k = scanAfter;
                        while (k < a.tokens.size()) {
                            const auto& tk = a.tokens[k];
                            if (tk.text == ";") {
                                endLine = tk.line;
                                endCol = tk.endCol;
                                nextI = k + 1;
                                break;
                            }
                            if (tk.text == "{" || tk.text == "}" || tk.kind == VslTokKind::Attribute) {
                                nextI = k;
                                break;
                            }
                            if (tk.line != tok.line && (tk.text == "func" || isVslTopDeclKeyword(tk.text))) {
                                nextI = k;
                                break;
                            }
                            endLine = tk.line;
                            endCol = tk.endCol;
                            ++k;
                            nextI = k;
                        }
                    }
                    if (endLine < nameTok.line || (endLine == nameTok.line && endCol < nameTok.endCol)) {
                        endLine = nameTok.line;
                        endCol = nameTok.endCol;
                    }
                    const std::string detail = kw + (typeStr.empty() ? "" : " " + typeStr);
                    const std::string hoverSig = kw + " " + nameTok.text + (typeStr.empty() ? "" : ": " + typeStr);
                    const int symKind = kw == "const" ? 14 : isBlock ? 23 : 13;
                    const int compKind = kw == "const" ? 21 : 6;
                    a.symbols.push_back({ nameTok.text, detail, hoverSig, symKind, compKind,
                                          tok.line, tok.col, endLine, endCol,
                                          nameTok.line, nameTok.col, nameTok.endCol, true });
                    i = nextI;
                    continue;
                }
            }
            if (!pendingAttr.empty()) pendingAttr.clear();
        } else {
            // 函数体内的局部变量（用于补全与悬停，不放入顶层 documentSymbol）
            if (tok.kind == VslTokKind::Ident && (tok.text == "let" || tok.text == "const")
                && i + 1 < a.tokens.size() && a.tokens[i + 1].kind == VslTokKind::Ident) {
                const auto& nameTok = a.tokens[i + 1];
                std::string typeStr;
                size_t nextI = i + 2;
                if (nextI < a.tokens.size() && a.tokens[nextI].text == ":") {
                    typeStr = collectType(nextI + 1, nextI);
                }
                const std::string hoverSig = tok.text + " " + nameTok.text + (typeStr.empty() ? "" : ": " + typeStr);
                a.symbols.push_back({ nameTok.text, typeStr, hoverSig, tok.text == "const" ? 14 : 13,
                                      tok.text == "const" ? 21 : 6,
                                      tok.line, tok.col, nameTok.line, nameTok.endCol,
                                      nameTok.line, nameTok.col, nameTok.endCol, false });
                i = nextI;
                continue;
            }
        }
        ++i;
    }
    return a;
}

struct Document {
    std::string uri, path, text;
    std::vector<std::string> lines;
    bool dirty = true;
    Json bundle;
    VslAnalysis vsl;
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

    static bool isVsl(const Document& d)
    {
        return isVslPath(d.uri) || isVslPath(d.path);
    }

    void setOverlays()
    {
        gSourceOverlay.clear();
        for (const auto& [uri, d] : docs) {
            if (!isVsl(d)) gSourceOverlay[canonical(d.path)] = d.text;
        }
    }

    void analyzeVslDoc(Document& d)
    {
        d.vsl = analyzeVsl(d.lines);
        d.dirty = false;
        std::string diags = "[";
        bool first = true;
        for (const auto& diag : d.vsl.diagnostics) {
            const int severity = diag.severity == "error" ? 1 : diag.severity == "warning" ? 2 : 3;
            diags += (first ? "" : ",");
            first = false;
            diags += "{\"range\":" + range(d, diag.line, diag.col, diag.endLine, diag.endCol)
                   + ",\"severity\":" + std::to_string(severity) + ",\"source\":\"vlangc\",\"message\":" + q(diag.message) + "}";
        }
        notify("textDocument/publishDiagnostics", "{\"uri\":" + q(d.uri) + ",\"diagnostics\":" + diags + "]}");
    }

    void analyzeDoc(Document& d)
    {
        if (isVsl(d)) {
            analyzeVslDoc(d);
            return;
        }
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

    bool vslTokenAt(const Document& d, const Json& params, size_t& outIdx) const
    {
        const int line = params["position"]["line"].asInt() + 1;
        const int col = toByteCol(d, line - 1, params["position"]["character"].asInt());
        size_t fallback = d.vsl.tokens.size();
        for (size_t i = 0; i < d.vsl.tokens.size(); ++i) {
            const auto& t = d.vsl.tokens[i];
            if (t.line != line) continue;
            if (t.kind != VslTokKind::Ident && t.kind != VslTokKind::Attribute) continue;
            if (col >= t.col && col <= t.endCol) {
                outIdx = i;
                return true;
            }
            if (col == t.endCol + 1 && fallback == d.vsl.tokens.size()) fallback = i;
        }
        if (fallback < d.vsl.tokens.size()) {
            outIdx = fallback;
            return true;
        }
        return false;
    }

    const VslSymbol* findVslSymbol(const VslAnalysis& a, const std::string& name) const
    {
        const VslSymbol* local = nullptr;
        for (const auto& s : a.symbols) {
            if (s.name != name) continue;
            if (s.topLevel) return &s;
            if (!local) local = &s;
        }
        return local;
    }

    std::string hoverVsl(const Document& d, const Json& params) const
    {
        size_t idx = 0;
        if (!vslTokenAt(d, params, idx)) return "null";
        const auto& tok = d.vsl.tokens[idx];
        if (idx > 0 && d.vsl.tokens[idx - 1].line == tok.line && d.vsl.tokens[idx - 1].text == ".") {
            return "null";
        }
        std::string md;
        if (const VslEntry* e = findVslEntry(tok.text)) {
            md = std::string("```vsl\n") + e->signature + "\n```\n\n" + e->doc;
        } else if (const VslSymbol* s = findVslSymbol(d.vsl, tok.text)) {
            md = "```vsl\n" + s->hoverSig + "\n```";
        } else {
            return "null";
        }
        return "{\"contents\":{\"kind\":\"markdown\",\"value\":" + q(md) + "},\"range\":"
             + range(d, tok.line, tok.col, tok.line, tok.endCol) + "}";
    }

    std::string definitionVsl(const Document& d, const Json& params) const
    {
        size_t idx = 0;
        if (!vslTokenAt(d, params, idx)) return "null";
        const auto& tok = d.vsl.tokens[idx];
        if (idx > 0 && d.vsl.tokens[idx - 1].line == tok.line && d.vsl.tokens[idx - 1].text == ".") {
            return "null";
        }
        const VslSymbol* s = findVslSymbol(d.vsl, tok.text);
        if (!s) return "null";
        return "{\"uri\":" + q(d.uri) + ",\"range\":" + range(d, s->nameLine, s->nameCol, s->nameLine, s->nameEndCol) + "}";
    }

    std::string symbolsVsl(const Document& d) const
    {
        std::string out = "[";
        bool first = true;
        for (const auto& s : d.vsl.symbols) {
            if (!s.topLevel) continue;
            const std::string r = range(d, s.line, s.col, s.endLine, s.endCol);
            const std::string sel = range(d, s.nameLine, s.nameCol, s.nameLine, s.nameEndCol);
            out += (first ? "" : ",") + std::string("{\"name\":") + q(s.name) + ",\"detail\":" + q(s.detail)
                 + ",\"kind\":" + std::to_string(s.kind) + ",\"range\":" + r + ",\"selectionRange\":" + sel
                 + ",\"children\":[]}";
            first = false;
        }
        return out + "]";
    }

    std::string completeVsl(const Document& d, const Json& params) const
    {
        VslAnalysis tmp;
        const VslAnalysis* a = &d.vsl;
        if (d.dirty) {
            tmp = analyzeVsl(d.lines);
            a = &tmp;
        }
        const int line0 = params["position"]["line"].asInt();
        const int col = toByteCol(d, line0, params["position"]["character"].asInt());
        bool afterDot = false;
        if (line0 >= 0 && line0 < static_cast<int>(d.lines.size())) {
            const std::string& lineText = d.lines[line0];
            const std::string before = lineText.substr(0, std::min(static_cast<size_t>(std::max(col - 1, 0)), lineText.size()));
            size_t start = before.size();
            while (start > 0 && (std::isalnum(static_cast<unsigned char>(before[start - 1])) || before[start - 1] == '_')) --start;
            if (start > 0 && before[start - 1] == '.') afterDot = true;
        }
        std::set<std::string> seen;
        std::string items = "[";
        bool first = true;
        auto addItem = [&](const std::string& label, int kind, const std::string& detail) {
            if (label.empty() || !seen.insert(label).second) return;
            items += (first ? "" : ",") + std::string("{\"label\":") + q(label) + ",\"kind\":" + std::to_string(kind);
            if (!detail.empty()) items += ",\"detail\":" + q(detail);
            items += "}";
            first = false;
        };
        if (afterDot) {
            for (const char* sw : kVslSwizzles) addItem(sw, 5, "swizzle");
        } else {
            for (const auto& s : a->symbols) {
                if (s.topLevel) addItem(s.name, s.compKind, s.hoverSig);
            }
            for (const auto& s : a->symbols) {
                if (!s.topLevel) addItem(s.name, s.compKind, s.hoverSig);
            }
            for (const auto& e : kVslEntries) {
                addItem(e.name, e.compKind, e.signature);
            }
        }
        return "{\"isIncomplete\":false,\"items\":" + items + "]}";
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
                            "\"completionProvider\":{\"triggerCharacters\":[\".\"]},"
                            "\"signatureHelpProvider\":{\"triggerCharacters\":[\"(\",\",\"]}},"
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
            const std::string savedUri = params["textDocument"]["uri"].asString();
            if (isVslPath(savedUri)) {
                auto it = docs.find(savedUri);
                if (it != docs.end()) it->second.dirty = true;
            } else {
                // 保存后其他打开的文件（导入了它）也重新分析
                for (auto& [uri, d] : docs) {
                    if (!isVsl(d)) d.dirty = true;
                }
            }
        } else if (method == "textDocument/didClose") {
            const std::string uri = params["textDocument"]["uri"].asString();
            docs.erase(uri);
            notify("textDocument/publishDiagnostics", "{\"uri\":" + q(uri) + ",\"diagnostics\":[]}");
        } else if (method == "textDocument/hover") {
            Document* d = doc(params);
            if (!d) return reply(id, "null");
            if (isVsl(*d)) return reply(id, hoverVsl(*d, params));
            const Json* r = refAt(*d, params);
            if (!r) return reply(id, "null");
            reply(id, "{\"contents\":{\"kind\":\"markdown\",\"value\":" + q("```vlang\n" + (*r)["hover"].asString() + "\n```") + "},\"range\":"
                          + range(*d, (*r)["line"].asInt(), (*r)["col"].asInt(), (*r)["line"].asInt(), (*r)["endCol"].asInt()) + "}");
        } else if (method == "textDocument/definition") {
            Document* d = doc(params);
            if (!d) return reply(id, "null");
            if (isVsl(*d)) return reply(id, definitionVsl(*d, params));
            const Json* r = refAt(*d, params);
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
            if (!d) return reply(id, "[]");
            if (isVsl(*d)) return reply(id, symbolsVsl(*d));
            reply(id, symbols(*d, d->bundle["symbols"]));
        } else if (method == "textDocument/completion") {
            auto it = docs.find(params["textDocument"]["uri"].asString());
            if (it == docs.end()) return reply(id, "[]");
            if (isVsl(it->second)) return reply(id, completeVsl(it->second, params));
            reply(id, complete(it->second, params));
        } else if (method == "textDocument/signatureHelp") {
            auto it = docs.find(params["textDocument"]["uri"].asString());
            if (it == docs.end() || isVsl(it->second)) return reply(id, "null");
            reply(id, signatureHelp(it->second, params));
        } else if (isRequest) {
            replyError(id, -32601, "不支持的请求：" + method);
        }
    }

    // 光标前的源码里还没闭合的括号（跳过字符串、字符与注释）。commas：每层里已有的逗号数
    struct OpenBracket { char c; size_t pos; int commas; };
    static std::vector<OpenBracket> openBrackets(const std::string& text)
    {
        std::vector<OpenBracket> stack;
        for (size_t i = 0; i < text.size(); ++i) {
            const char c = text[i];
            if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
                while (i < text.size() && text[i] != '\n') ++i;
            } else if (c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
                i += 2;
                while (i + 1 < text.size() && !(text[i] == '*' && text[i + 1] == '/')) ++i;
                ++i;
            } else if (c == '"' || c == '\'') {
                for (++i; i < text.size() && text[i] != c && text[i] != '\n'; ++i) {
                    if (text[i] == '\\') ++i;
                }
            } else if (c == '(' || c == '[' || c == '{') {
                stack.push_back({ c, i, 0 });
            } else if (c == ')' || c == ']' || c == '}') {
                if (!stack.empty()) stack.pop_back();
            } else if (c == ',' && !stack.empty()) {
                stack.back().commas++;
            }
        }
        return stack;
    }

    // 补上还没闭合的括号：先结束光标所在的表达式语句，再逐层闭合代码块
    static std::string closers(const std::vector<OpenBracket>& stack)
    {
        std::string out;
        bool needSemi = true;
        for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
            if (it->c == '(' || it->c == '[') {
                out += it->c == '(' ? ")" : "]";
                needSemi = true;
            } else {
                if (needSemi) out += ";";
                out += "\n}";
                needSemi = false;
            }
        }
        if (needSemi) out += ";";
        return out;
    }

    static bool topLevelLine(const std::string& line)
    {
        static const char* const starts[] = { "func ", "class ", "struct ", "union ", "enum ", "interface ", "const ",
                                              "extern ", "import ", "pub ", "export ", "@", "test " };
        for (const char* k : starts) if (line.starts_with(k)) return true;
        return false;
    }

    static std::string joinLines(const std::vector<std::string>& lines, size_t from, size_t to)
    {
        std::string text;
        for (size_t i = from; i < to && i < lines.size(); ++i) text += lines[i] + "\n";
        return text;
    }

    // 光标处放好占位名字的几种源码，由弱到强地修补：
    //   1. 只替换光标处的名字片段，其余原样
    //   2. 截到光标处，补全还没闭合的括号，再接上后面的顶层声明（光标所在的函数里后面的代码不要）
    //   3. 只保留 import：模块成员总能补全
    std::vector<std::string> probeTexts(const Document& d, int line0, const std::string& cut, const std::string& probe,
                                        const std::string& rest, const std::string& moduleTarget)
    {
        std::vector<std::string> texts;
        std::vector<std::string> lines = d.lines;
        lines[line0] = cut + probe + rest;
        texts.push_back(joinLines(lines, 0, lines.size()));
        const std::string head = joinLines(d.lines, 0, line0) + cut + probe;
        std::string text = head + closers(openBrackets(head)) + "\n";
        size_t next = line0 + 1;
        while (next < d.lines.size() && !topLevelLine(d.lines[next])) ++next;
        texts.push_back(text + joinLines(d.lines, next, d.lines.size()));
        std::string imports;
        for (const auto& l : d.lines) {
            const size_t p = l.find_first_not_of(" \t");
            if (p != std::string::npos && l.compare(p, 7, "import ") == 0) imports += l + "\n";
        }
        texts.push_back(imports + "func main() {\n    " + (moduleTarget.empty() ? "__lsp_hole" : moduleTarget + ".__lsp_member") + ";\n}\n");
        return texts;
    }

    // 在子进程里分析这段源码（代替文档的内容），返回 completionItems 的结果
    Json runProbe(Document& d, const std::string& text)
    {
        const std::string saved = d.text;
        d.text = text;
        setOverlays();
        d.text = saved;
        const std::string path = d.path;
        const auto dirs = includeDirs;
        bool ok = false;
        Json result = parseJson(inChild([&] { return completionItems(path, dirs); }), &ok);
        return ok ? result : Json{};
    }

    Json probeItems(Document& d, const std::vector<std::string>& texts)
    {
        for (const auto& text : texts) {
            Json result = runProbe(d, text);
            if (result["hit"].type == Json::Bool && result["hit"].b) return result;
        }
        return Json{};
    }

    static bool identChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

    std::string complete(Document& d, const Json& params)
    {
        const int line0 = params["position"]["line"].asInt();
        if (line0 < 0 || line0 >= static_cast<int>(d.lines.size())) return "[]";
        const int col = toByteCol(d, line0, params["position"]["character"].asInt()); // 光标（从 1 开始）
        const std::string& lineText = d.lines[line0];
        const std::string before = lineText.substr(0, std::min(static_cast<size_t>(std::max(col - 1, 0)), lineText.size()));
        // 光标前的名字片段，以及它前面的 "目标."
        size_t start = before.size();
        while (start > 0 && identChar(before[start - 1])) --start;
        std::string rest = lineText.substr(before.size());
        size_t skip = 0;
        while (skip < rest.size() && identChar(rest[skip])) ++skip; // 光标在名字中间：整个名字都换掉
        rest = rest.substr(skip);
        const bool dot = start > 0 && before[start - 1] == '.';
        std::string moduleTarget;
        if (dot) {
            size_t t = start - 1;
            while (t > 0 && identChar(before[t - 1])) --t;
            if (t == 0 || before[t - 1] != '.') moduleTarget = before.substr(t, start - 1 - t);
        }
        const std::string cut = before.substr(0, dot ? start - 1 : start);
        Json result = probeItems(d, probeTexts(d, line0, cut, dot ? ".__lsp_member" : "__lsp_hole", rest, dot ? moduleTarget : ""));
        std::string items = "[";
        bool first = true;
        for (const auto& it : result["items"].arr) {
            items += (first ? "" : ",") + std::string("{\"label\":") + q(it["label"].asString()) + ",\"kind\":"
                   + std::to_string(it["kind"].asInt(6));
            if (!it["detail"].asString().empty()) items += ",\"detail\":" + q(it["detail"].asString());
            if (!it["doc"].asString().empty()) {
                items += ",\"documentation\":{\"kind\":\"markdown\",\"value\":" + q(it["doc"].asString()) + "}";
            }
            if (it["kind"].asInt() == 14) items += ",\"sortText\":\"~" + it["label"].asString() + "\""; // 关键字排在名字后面
            items += "}";
            first = false;
        }
        return "{\"isIncomplete\":false,\"items\":" + items + "]}";
    }

    // 签名提示：光标所在的调用，以及正在写第几个参数
    std::string signatureHelp(Document& d, const Json& params)
    {
        const int line0 = params["position"]["line"].asInt();
        if (line0 < 0 || line0 >= static_cast<int>(d.lines.size())) return "null";
        const int col = toByteCol(d, line0, params["position"]["character"].asInt());
        const std::string& lineText = d.lines[line0];
        const std::string head = joinLines(d.lines, 0, line0)
                               + lineText.substr(0, std::min(static_cast<size_t>(std::max(col - 1, 0)), lineText.size()));
        const auto stack = openBrackets(head);
        if (stack.empty() || stack.back().c != '(') return "null";
        // 括号前的被调用者：a.b.c 或者 new C
        size_t end = stack.back().pos;
        while (end > 0 && (head[end - 1] == ' ' || head[end - 1] == '\t')) --end;
        size_t begin = end;
        while (begin > 0 && (identChar(head[begin - 1]) || head[begin - 1] == '.')) --begin;
        std::string callee = head.substr(begin, end - begin);
        if (callee.empty() || callee.front() == '.' || callee.back() == '.') return "null";
        const size_t lastDot = callee.rfind('.');
        const std::string name = lastDot == std::string::npos ? callee : callee.substr(lastDot + 1);
        const std::string target = lastDot == std::string::npos ? "" : callee.substr(0, lastDot);
        const std::string probeHead = head.substr(0, begin) + (target.empty() ? "__lsp_hole" : target + ".__lsp_member");
        size_t next = line0 + 1;
        while (next < d.lines.size() && !topLevelLine(d.lines[next])) ++next;
        std::vector<std::string> texts = { probeHead + closers(openBrackets(probeHead)) + "\n" + joinLines(d.lines, next, d.lines.size()) };
        if (target.find('.') == std::string::npos) {
            std::string imports;
            for (const auto& l : d.lines) {
                const size_t p = l.find_first_not_of(" \t");
                if (p != std::string::npos && l.compare(p, 7, "import ") == 0) imports += l + "\n";
            }
            texts.push_back(imports + "func main() {\n    " + (target.empty() ? "__lsp_hole" : target + ".__lsp_member") + ";\n}\n");
        }
        Json result = probeItems(d, texts);
        for (const auto& it : result["items"].arr) {
            if (it["label"].asString() != name || it["detail"].asString().empty()) continue;
            std::string ps;
            for (const auto& p : it["params"].arr) ps += (ps.empty() ? "" : ",") + std::string("{\"label\":") + q(p.asString()) + "}";
            if (ps.empty() && it["kind"].asInt() != 3 && it["kind"].asInt() != 2) continue;
            std::string sig = "{\"label\":" + q(it["detail"].asString()) + ",\"parameters\":[" + ps + "]";
            if (!it["doc"].asString().empty()) sig += ",\"documentation\":{\"kind\":\"markdown\",\"value\":" + q(it["doc"].asString()) + "}";
            return "{\"signatures\":[" + sig + "}],\"activeSignature\":0,\"activeParameter\":" + std::to_string(stack.back().commas) + "}";
        }
        return "null";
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
