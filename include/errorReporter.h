#pragma once
#include <string>

struct ASTNode;

extern bool hasError;     // 是否已报告过错误
extern int errorCount;    // 已报告的错误数量
extern int warningCount;  // 已报告的警告数量

enum class ColorMode { Auto, Always, Never };

void setColorMode(ColorMode mode);
void setErrorLimit(int limit); // 0 表示不限制；默认 20
void setWarningsAsErrors(bool enable);
void setSuppressWarnings(bool enable);
bool errorLimitReached();

// 加载源代码文件，供错误输出时显示上下文，并将其设为当前文件（currentFileId）
bool loadSourceFile(const std::string& filename);
// 登记一段编译器内建的源码，并设为当前文件
void addBuiltinSource(const std::string& name);

// 使用行列号或 AST 节点报告错误，自动输出行号边栏、源码片段与 ^~~~~ 范围高亮
void reportErrorAt(const std::string& category, int lineno, int column, const std::string& msg);
void reportErrorAt(const ASTNode& node, const std::string& category, const std::string& msg);
void reportErrorSpan(const std::string& category, int lineno, int column, int endLine, int endCol,
                     const std::string& msg, const std::string& fixit = "");
void reportErrorWithFixIt(const ASTNode& node, const std::string& category,
                          const std::string& msg, const std::string& fixit);

// 警告输出，不会中断编译
void reportWarningAt(const std::string& category, int lineno, int column, const std::string& msg);
void reportWarningAt(const ASTNode& node, const std::string& category, const std::string& msg);

// 附加注释（Clang 风格 note:），用于指向先前声明、候选签名或基类方法
void reportNoteAt(int fileId, int lineno, int column, int endLine, int endCol, const std::string& msg);
void reportNoteAt(const ASTNode& node, const std::string& msg);

// 输出最终的错误/警告统计汇总
void printDiagnosticSummary();

// 当前源文件名，若尚未设置则为空
const std::string& currentSourceFile();
std::string sourceFileName(int fileId);

// Levenshtein 编辑距离（供语义分析拼写纠错使用）
int editDistance(const std::string& a, const std::string& b);
