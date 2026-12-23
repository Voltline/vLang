#include "errorReporter.h"
#include "ast.h"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <vector>


namespace {

struct SourceFile {
    std::string name;
    std::vector<std::string> lines;
};
std::vector<SourceFile> gFiles;

const SourceFile& sourceFile(int fileId)
{
    static const SourceFile unknown{ "<未知文件>", {} };
    return fileId >= 0 && fileId < static_cast<int>(gFiles.size()) ? gFiles[fileId] : unknown;
}

void printSourceContext(const std::vector<std::string>& lines, int lineno, int column)
{
    if (lineno <= 0 || lineno > static_cast<int>(lines.size()))
        return;

    const std::string& line = lines[lineno - 1];
    std::cerr << "  " << line << '\n' << "  ";

    int caretColumn = std::max(column, 1);
    for (int i = 1; i < caretColumn; ++i) {
        char ch = (i - 1 < static_cast<int>(line.size())) ? line[i - 1] : ' ';
        std::cerr << (ch == '\t' ? '\t' : ' ');
    }
    std::cerr << "^" << std::endl;
}

void printMessage(int fileId, const char* severity, const std::string& category, int lineno, int column, const std::string& msg)
{
    const SourceFile& file = sourceFile(fileId);
    const int safeLine = std::max(lineno, 1);
    const int safeColumn = std::max(column, 1);
    std::cerr << file.name << ':' << safeLine << ':' << safeColumn << ": "
              << severity << ": [" << category << "] " << msg << std::endl;
    printSourceContext(file.lines, safeLine, safeColumn);
}

const char* const errorLabel = "\033[1;31merror\033[0m";
const char* const warningLabel = "\033[1;33mwarning\033[0m";

} // namespace

int currentFileId = -1;
int errorCount = 0;

bool loadSourceFile(const std::string& filename)
{
    std::ifstream in(filename);
    if (!in.is_open()) {
        std::cerr << "无法读取源文件: " << filename << std::endl;
        return false;
    }
    addBuiltinSource(filename);
    std::string line;
    while (std::getline(in, line)) gFiles.back().lines.push_back(line);
    return true;
}

void addBuiltinSource(const std::string& name)
{
    gFiles.push_back({ name, {} });
    currentFileId = static_cast<int>(gFiles.size()) - 1;
}

const std::string& currentSourceFile()
{
    return sourceFile(currentFileId).name;
}

void reportErrorAt(const std::string& category, int lineno, int column, const std::string& msg)
{
    printMessage(currentFileId, errorLabel, category, lineno, column, msg);
    hasError = true;
    ++errorCount;
}

void reportErrorAt(const ASTNode& node, const std::string& category, const std::string& msg)
{
    printMessage(node.fileId, errorLabel, category, node.lineno, node.column, msg);
    hasError = true;
    ++errorCount;
}

void reportWarningAt(const std::string& category, int lineno, int column, const std::string& msg)
{
    printMessage(currentFileId, warningLabel, category, lineno, column, msg);
}

void reportWarningAt(const ASTNode& node, const std::string& category, const std::string& msg)
{
    printMessage(node.fileId, warningLabel, category, node.lineno, node.column, msg);
}
