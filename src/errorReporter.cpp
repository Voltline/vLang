#include "errorReporter.h"
#include "ast.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <unistd.h>
#include <vector>

namespace {

struct SourceFile {
    std::string name;
    std::vector<std::string> lines;
};

std::vector<SourceFile> gFiles;
ColorMode gColorMode = ColorMode::Auto;
int gErrorLimit = 20;
bool gLimitNotified = false;
bool gWarningsAsErrors = false;
bool gSuppressWarnings = false;

bool useColor()
{
    if (gColorMode == ColorMode::Always) return true;
    if (gColorMode == ColorMode::Never) return false;
    if (std::getenv("NO_COLOR") != nullptr) return false;
    return isatty(STDERR_FILENO) != 0;
}

std::string colorize(const char* code, const std::string& text)
{
    if (!useColor()) return text;
    return std::string(code) + text + "\033[0m";
}

const SourceFile& sourceFile(int fileId)
{
    static const SourceFile unknown{ "<未知文件>", {} };
    return fileId >= 0 && fileId < static_cast<int>(gFiles.size()) ? gFiles[fileId] : unknown;
}

void printSourceContext(const std::vector<std::string>& lines,
                        int lineno, int column, int endLine, int endCol,
                        const char* caretColor, const std::string& fixit)
{
    if (lineno <= 0 || lineno > static_cast<int>(lines.size()))
        return;

    const std::string& line = lines[lineno - 1];
    std::string numStr = std::to_string(lineno);
    int gutterWidth = std::max(static_cast<int>(numStr.size()), 4);
    std::string pad(static_cast<size_t>(gutterWidth), ' ');

    // 源码行
    std::cerr << std::setw(gutterWidth) << lineno << " | " << line << '\n';

    // 高亮行：^~~~~
    std::cerr << pad << " | ";
    int startCol = std::max(column, 1);
    int spanLen = 1;
    if (endLine == lineno && endCol >= startCol) {
        spanLen = endCol - startCol + 1;
    } else if (endLine > lineno && static_cast<int>(line.size()) >= startCol) {
        spanLen = static_cast<int>(line.size()) - startCol + 1;
    }
    spanLen = std::max(spanLen, 1);

    std::string prefix;
    for (int i = 1; i < startCol; ++i) {
        char ch = (i - 1 < static_cast<int>(line.size())) ? line[i - 1] : ' ';
        prefix += (ch == '\t' ? '\t' : ' ');
    }
    std::string marker = "^" + std::string(static_cast<size_t>(spanLen - 1), '~');
    std::cerr << prefix << colorize(caretColor, marker) << '\n';

    // 可选 Fix-It 建议行
    if (!fixit.empty()) {
        std::cerr << pad << " | " << prefix << colorize("\033[1;32m", fixit) << '\n';
    }
}

struct ErrorContext {
    int fileId, line, column;
    std::string msg;
};
std::vector<ErrorContext> gContexts;

void printMessage(int fileId, const char* severityText, const char* severityColor,
                  const std::string& category, int lineno, int column, int endLine, int endCol,
                  const std::string& msg, const std::string& fixit = "");

// 错误之后由内到外列出上下文
void printContexts()
{
    for (auto it = gContexts.rbegin(); it != gContexts.rend(); ++it) {
        printMessage(it->fileId, "note", "\033[1;36m", "", it->line, it->column, it->line, it->column, it->msg);
    }
}

std::function<void(const Diagnostic&)> gSink;

void printMessage(int fileId, const char* severityText, const char* severityColor,
                  const std::string& category, int lineno, int column, int endLine, int endCol,
                  const std::string& msg, const std::string& fixit)
{
    if (gSink) {
        gSink(Diagnostic{ sourceFile(fileId).name, severityText, category, lineno, column, endLine, endCol, msg, fixit });
        return;
    }
    const SourceFile& file = sourceFile(fileId);
    const int safeLine = std::max(lineno, 1);
    const int safeCol = std::max(column, 1);
    std::string loc = file.name + ":" + std::to_string(safeLine) + ":" + std::to_string(safeCol) + ": ";
    std::cerr << colorize("\033[1m", loc)
              << colorize(severityColor, severityText) << ": ";
    if (!category.empty()) {
        std::cerr << "[" << category << "] ";
    }
    std::cerr << msg << '\n';
    printSourceContext(file.lines, safeLine, safeCol, endLine, endCol, severityColor, fixit);
    if (std::string(severityText) == "error") printContexts();
}

bool checkErrorLimit()
{
    if (gErrorLimit > 0 && errorCount >= gErrorLimit) {
        if (!gLimitNotified) {
            gLimitNotified = true;
            std::cerr << colorize("\033[1;31m", "fatal error")
                      << ": 错误数量已达上限 (" << gErrorLimit << ")，停止输出更多错误（可用 -ferror-limit=0 显示全部）\n";
        }
        return true;
    }
    return false;
}

} // namespace

std::string sourceFileName(int fileId)
{
    return sourceFile(fileId).name;
}

int currentFileId = -1;
int errorCount = 0;
int warningCount = 0;

void setColorMode(ColorMode mode) { gColorMode = mode; }
void setDiagnosticSink(std::function<void(const Diagnostic&)> sink) { gSink = std::move(sink); }
void setErrorLimit(int limit) { gErrorLimit = limit; gLimitNotified = false; }
void setWarningsAsErrors(bool enable) { gWarningsAsErrors = enable; }
void setSuppressWarnings(bool enable) { gSuppressWarnings = enable; }
bool errorLimitReached() { return gErrorLimit > 0 && errorCount >= gErrorLimit; }

bool loadSourceFile(const std::string& filename)
{
    std::ifstream in(filename);
    if (!in.is_open()) {
        std::cerr << colorize("\033[1;31m", "error") << ": 无法读取源文件: " << filename << std::endl;
        return false;
    }
    addBuiltinSource(filename);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        gFiles.back().lines.push_back(line);
    }
    return true;
}

void addBuiltinSource(const std::string& name, const char* text)
{
    gFiles.push_back({ name, {} });
    currentFileId = static_cast<int>(gFiles.size()) - 1;
    if (!text) return;
    std::string line;
    for (const char* p = text; *p; ++p) {
        if (*p == '\n') { gFiles.back().lines.push_back(line); line.clear(); }
        else line += *p;
    }
    if (!line.empty()) gFiles.back().lines.push_back(line);
}

std::string paddedSourceRange(int fileId, int l1, int c1, int l2, int c2)
{
    const auto& lines = sourceFile(fileId).lines;
    if (l1 < 1 || l2 > static_cast<int>(lines.size()) || l2 < l1) return "";
    std::string out(static_cast<size_t>(l1 - 1), '\n');
    for (int l = l1; l <= l2; ++l) {
        const std::string& text = lines[static_cast<size_t>(l - 1)];
        const size_t from = l == l1 ? static_cast<size_t>(c1 - 1) : 0;
        const size_t to = l == l2 ? std::min(text.size(), static_cast<size_t>(c2)) : text.size();
        if (l == l1) out += std::string(from, ' ');
        if (from < to) out += text.substr(from, to - from);
        out += '\n';
    }
    return out;
}

void pushErrorContext(int fileId, int line, int column, const std::string& msg)
{
    gContexts.push_back({ fileId, line, column, msg });
}

void popErrorContext()
{
    if (!gContexts.empty()) gContexts.pop_back();
}

const std::string& currentSourceFile()
{
    return sourceFile(currentFileId).name;
}

void reportErrorSpan(const std::string& category, int lineno, int column, int endLine, int endCol,
                     const std::string& msg, const std::string& fixit)
{
    hasError = true;
    if (checkErrorLimit()) return;
    ++errorCount;
    printMessage(currentFileId, "error", "\033[1;31m", category, lineno, column, endLine, endCol, msg, fixit);
}

void reportErrorAt(const std::string& category, int lineno, int column, const std::string& msg)
{
    reportErrorSpan(category, lineno, column, lineno, column, msg);
}

void reportErrorAt(const ASTNode& node, const std::string& category, const std::string& msg)
{
    hasError = true;
    if (checkErrorLimit()) return;
    ++errorCount;
    int endL = node.endLine > 0 ? node.endLine : node.lineno;
    int endC = node.endColumn > 0 ? node.endColumn : node.column;
    printMessage(node.fileId, "error", "\033[1;31m", category, node.lineno, node.column, endL, endC, msg);
}

void reportErrorWithFixIt(const ASTNode& node, const std::string& category,
                          const std::string& msg, const std::string& fixit)
{
    hasError = true;
    if (checkErrorLimit()) return;
    ++errorCount;
    int endL = node.endLine > 0 ? node.endLine : node.lineno;
    int endC = node.endColumn > 0 ? node.endColumn : node.column;
    printMessage(node.fileId, "error", "\033[1;31m", category, node.lineno, node.column, endL, endC, msg, fixit);
}

void reportWarningAt(const std::string& category, int lineno, int column, const std::string& msg)
{
    if (gSuppressWarnings) return;
    if (gWarningsAsErrors) {
        reportErrorSpan(category, lineno, column, lineno, column, msg + " [-Werror]");
        return;
    }
    ++warningCount;
    printMessage(currentFileId, "warning", "\033[1;33m", category, lineno, column, lineno, column, msg);
}

void reportWarningAt(const ASTNode& node, const std::string& category, const std::string& msg)
{
    if (gSuppressWarnings) return;
    if (gWarningsAsErrors) {
        hasError = true;
        if (checkErrorLimit()) return;
        ++errorCount;
        int endL = node.endLine > 0 ? node.endLine : node.lineno;
        int endC = node.endColumn > 0 ? node.endColumn : node.column;
        printMessage(node.fileId, "error", "\033[1;31m", category, node.lineno, node.column, endL, endC, msg + " [-Werror]");
        return;
    }
    ++warningCount;
    int endL = node.endLine > 0 ? node.endLine : node.lineno;
    int endC = node.endColumn > 0 ? node.endColumn : node.column;
    printMessage(node.fileId, "warning", "\033[1;33m", category, node.lineno, node.column, endL, endC, msg);
}

void reportNoteAt(int fileId, int lineno, int column, int endLine, int endCol, const std::string& msg)
{
    if (gLimitNotified) return;
    printMessage(fileId, "note", "\033[1;36m", "", lineno, column, endLine, endCol, msg);
}

void reportNoteAt(const ASTNode& node, const std::string& msg)
{
    int endL = node.endLine > 0 ? node.endLine : node.lineno;
    int endC = node.endColumn > 0 ? node.endColumn : node.column;
    reportNoteAt(node.fileId, node.lineno, node.column, endL, endC, msg);
}

void printDiagnosticSummary()
{
    if (errorCount == 0 && warningCount == 0) return;
    if (warningCount > 0 && errorCount > 0) {
        std::cerr << warningCount << " 个警告和 " << errorCount << " 个错误已生成。\n";
    } else if (errorCount > 0) {
        std::cerr << errorCount << " 个错误已生成。\n";
    } else {
        std::cerr << warningCount << " 个警告已生成。\n";
    }
}

int editDistance(const std::string& a, const std::string& b)
{
    const size_t m = a.size(), n = b.size();
    std::vector<int> prev(n + 1), curr(n + 1);
    for (size_t j = 0; j <= n; ++j) prev[j] = static_cast<int>(j);
    for (size_t i = 1; i <= m; ++i) {
        curr[0] = static_cast<int>(i);
        for (size_t j = 1; j <= n; ++j) {
            int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            curr[j] = std::min({ prev[j] + 1, curr[j - 1] + 1, prev[j - 1] + cost });
        }
        std::swap(prev, curr);
    }
    return prev[n];
}
