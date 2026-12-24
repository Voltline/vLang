#pragma once
#include "ast.h"
#include <functional>
#include <unordered_map>

// ===== 代码生成工具函数 =====
llvm::Type* buildArrayType(llvm::Type* elementType, const std::vector<int>& dims);
llvm::Type* typeInfoToLLVMType(const TypeInfo& typeInfo, llvm::LLVMContext& ctx, bool decayArrayToPointer);
llvm::Type* typeInfoToLLVMValueType(const TypeInfo& typeInfo, llvm::LLVMContext& ctx);
llvm::Value* castValueToType(llvm::Value* value, llvm::Type* targetType, CodeGenContext& ctx);
llvm::Value* castTypedValue(llvm::Value* value, const TypeInfo& srcType, const TypeInfo& dstType, CodeGenContext& ctx);
llvm::Value* defaultValueForType(const TypeInfo& typeInfo, CodeGenContext& ctx);
std::string buildCtorName(const std::string& className, size_t paramCount);
std::string buildDtorName(const std::string& className);
TypeInfo typeInfoFromSymbol(const SymbolInfo* symbol);
void ensureStringRuntimeDeclared(CodeGenContext& ctx);
// 解析 f 字符串的格式说明，格式有误时返回 false
bool parseFormatSpec(const std::string& text, FormatSpec& spec);

// ===== 复合类型 =====
// 类型的规范名称，用于报错信息，也用作多返回值与函数类型的类型标识
std::string describeType(const TypeInfo& type);
// 多返回值：以匿名类表示，只有一个元素时就是该元素的类型
TypeInfo makeTupleType(std::vector<TypeInfo> elements);
// 函数值：指向 GC 对象的指针，typeParams 依次为返回类型与各形参类型
TypeInfo makeFuncType(const TypeInfo& returnType, const std::vector<TypeInfo>& params);
bool isTupleType(const TypeInfo& type);
bool isFuncValueType(const TypeInfo& type);
bool isErrorType(const TypeInfo& type); // error 或其子类的引用

// ===== 继承 =====
bool isSubclassOf(const std::string& derived, const std::string& base); // 含相同的类
// 处于继承关系中的类，其实例带有虚表指针
bool isPolymorphic(const std::string& className);
extern const char* const vtableFieldName;
// 该构造函数由哪个类提供：类自身没有定义任何构造函数时沿用父类的；没有匹配项时返回空串
std::string ctorOwner(const std::string& className, size_t paramCount);
// 对象的虚表。checkNil：obj 可能为空，此时得到静态类型的虚表
llvm::Value* emitVTable(llvm::Value* obj, const std::string& staticClass, bool checkNil, CodeGenContext& ctx);
llvm::Constant* getVTable(const std::string& className, CodeGenContext& ctx);
// 反射信息 { 类名, 字段数, 字段名表, 方法数, 方法名表 }，由虚表的首个槽位引用
llvm::StructType* classInfoType(CodeGenContext& ctx);

// 函数生成期间接管 CodeGenContext 中的函数级状态与插入点，析构时恢复外层
struct FunctionScope {
    explicit FunctionScope(CodeGenContext& ctx);
    ~FunctionScope();
    FunctionScope(const FunctionScope&) = delete;
    FunctionScope& operator=(const FunctionScope&) = delete;
private:
    CodeGenContext& ctx;
    FunctionState saved;
    llvm::IRBuilder<>::InsertPoint savedIP;
    llvm::Function* savedFunction;
    llvm::BasicBlock* savedBlock;
};

// 生成函数体：准备返回槽与返回块后执行 body，body 必须以 emitReturn 结束
void emitFunctionBody(CodeGenContext& ctx, llvm::Function* function, const TypeInfo& returnType,
                      const std::function<void()>& body);
// 返回类型对应的 LLVM 类型；void 为 LLVM void
llvm::Type* returnLLVMType(const TypeInfo& type, CodeGenContext& ctx);

// 在当前函数入口块分配栈空间（循环体内的变量不会让栈持续增长）
llvm::AllocaInst* createEntryAlloca(CodeGenContext& ctx, llvm::Type* type, const llvm::Twine& name = "");
// 取得（必要时声明）运行时函数
llvm::FunctionCallee runtimeFn(CodeGenContext& ctx, const std::string& name,
                               llvm::Type* ret, llvm::ArrayRef<llvm::Type*> args);

// ===== 类型分类 =====
bool isStringType(const TypeInfo& type);
bool isContainerType(const TypeInfo& type);
bool isClassValueType(const TypeInfo& type);
bool isGCPointerType(const TypeInfo& type);
// 该类型的值是否持有需要释放的资源
bool ownsResource(const TypeInfo& type);

// ===== RAII 清理函数 =====
// 为单个清理条目生成释放 IR
void emitCleanupForEntry(CodeGenContext& ctx, const CleanupEntry& entry);
// 生成当前作用域的清理代码并弹出
void emitScopeCleanup(CodeGenContext& ctx);
// 从最内层清理到 depth 层（不弹出），用于 break / continue / return
void emitCleanupDownTo(CodeGenContext& ctx, size_t depth);

// ===== 所有权 =====
// 表达式产生了拥有型的新值（拼接、函数返回、pop 等）：登记后由语句结束时释放，除非被 takeOwned 接管
llvm::Value* trackOwned(llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx);
// 取得值的所有权：临时值直接接管，借用值则复制一份（容器为增加引用）
llvm::Value* takeOwned(llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx);
// 语句结束：释放未被接管的临时值，并恢复 GC 临时根水位
void flushTemps(CodeGenContext& ctx);
// 当前语句登记过 GC 临时根，flushTemps 时需要恢复水位
void markGCTemps(CodeGenContext& ctx);
// 求值 val 之后还要求值 later：若 later 可能执行用户代码，保证 val 仍然有效
llvm::Value* stabilize(llvm::Value* val, const Expr* expr, bool laterMayRun, CodeGenContext& ctx);
bool mayRunCode(const Expr* expr);

// 变量写入默认值（字符串 / 指针 / 数值清零，容器新建）
void emitDefaultInit(llvm::Value* addr, const TypeInfo& type, CodeGenContext& ctx, bool createContainers = true);
// 为已初始化的变量登记 GC 根与 RAII 清理
void bindVariable(llvm::Value* addr, const TypeInfo& type, CodeGenContext& ctx);
// 函数形参：分配栈空间、按需取得私有副本并登记
void bindParameter(llvm::Argument& arg, SymbolInfo* symbol, const TypeInfo& type, CodeGenContext& ctx);
// 覆盖已有的值：释放旧值、写入拥有型新值；owner 为字段所属对象的指针，目标不是对象字段时为 nullptr
void emitReplace(llvm::Value* addr, llvm::Value* ownedVal, const TypeInfo& type, llvm::Value* owner, CodeGenContext& ctx);
// 对 addr 处的 GC 指针（或类实例中的所有 GC 指针字段）逐个调用运行时函数 fnName(ptr)
void emitForEachPointer(llvm::Value* addr, const TypeInfo& type, const char* fnName, CodeGenContext& ctx);
// 把 val 转换为目标类型；不兼容时报告错误并返回 nullptr。expr 为 val 的来源，可为 nullptr
llvm::Value* convertValue(const ASTNode& node, const Expr* expr, llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx);
llvm::Value* convertValue(const ASTNode& node, const TypeInfo& source, llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx);

// ===== 左值 =====
SymbolInfo* identSymbol(const IdentExpr* ident);
bool isLValue(const Expr* expr);
// 左值的地址；若为对象字段，owner 得到所属对象的指针
llvm::Value* emitAddress(const Expr* expr, CodeGenContext& ctx, llvm::Value** owner = nullptr);
// 类实例的地址：对象指针的值、左值的地址，或存放右值的临时空间
llvm::Value* emitObjectPointer(const Expr* target, CodeGenContext& ctx);
llvm::Value* loadValue(llvm::Value* addr, const TypeInfo& type, CodeGenContext& ctx);

// ===== 容器元素 =====
// 求值下标：map 转换为键类型，其余转换为 i64
llvm::Value* emitIndex(const Expr* index, const TypeInfo& container, CodeGenContext& ctx);
llvm::Value* emitElementPointer(llvm::Value* containerPtr, const TypeInfo& container, llvm::Value* index, CodeGenContext& ctx);
// 写入元素，ownedVal 的所有权转移给容器
void emitElementStore(llvm::Value* containerPtr, const TypeInfo& container, llvm::Value* index, llvm::Value* ownedVal, CodeGenContext& ctx);

// ===== 运算与调用 =====
// 整数运算的公共类型：任一侧为 i64 则 i64，否则 int
llvm::Type* promotedIntType(llvm::Value* lhs, llvm::Value* rhs, CodeGenContext& ctx);
llvm::Value* emitArithmetic(const ASTNode& node, char op, llvm::Value* lhs, llvm::Value* rhs, CodeGenContext& ctx);
llvm::Value* emitArithmetic(const ASTNode& node, char op, llvm::Value* lhs, llvm::Value* rhs,
                            const TypeInfo& lhsType, const TypeInfo& rhsType, CodeGenContext& ctx);
// 按形参类型生成实参。runsUserCode：被调函数可能执行用户代码，此时借用的字符串须保证在其执行期间有效
bool emitArguments(const ASTNode& node, const ArgList* args, const std::vector<TypeInfo>& paramTypes,
                   std::vector<llvm::Value*>& out, CodeGenContext& ctx, bool runsUserCode = true);
// 处理调用结果：void 返回 0，拥有型结果登记为临时值
llvm::Value* finishCall(llvm::Value* call, const TypeInfo& returnType, CodeGenContext& ctx);
// 把具名函数包装为函数值
llvm::Value* emitFunctionValue(const ASTNode& node, SymbolInfo* function, CodeGenContext& ctx);
// 调用函数值
llvm::Value* emitValueCall(const ASTNode& node, const Expr* callee, const ArgList* args, CodeGenContext& ctx);
// 按值捕获变量，生成匿名函数对象
llvm::Value* emitClosure(const LambdaExpr& lambda, CodeGenContext& ctx);
// 该类型的变量位于堆对象中时，写入需要知道所属对象
bool needsOwner(const TypeInfo& type);
// 调用函数符号（用户函数 / extern / 内置）
llvm::Value* emitCall(const ASTNode& node, SymbolInfo* function, const ArgList* args, CodeGenContext& ctx);
// return 语句 / 函数末尾返回值
void emitReturn(const ASTNode& node, const Expr* value, CodeGenContext& ctx);
// 返回槽已写好：执行全部清理后跳转到返回块（不改变临时值的登记状态之外的编译期状态）
void emitLeaveFunction(CodeGenContext& ctx, bool hasValue);
// 执行并移除当前作用域登记的 defer
void emitDefers(CodeGenContext& ctx);
// 若 expr 是本函数拥有的局部变量，则把它移出（变量置空）；返回是否成功。存在 defer 时不移动
bool moveLocal(const Expr* expr, llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx);

// ===== 字符串 =====
llvm::Value* stringLen(llvm::Value* str, CodeGenContext& ctx);
// data 指针；空串（NULL）替换为 ""，可安全传给 C 函数
llvm::Value* stringData(llvm::Value* str, CodeGenContext& ctx);
llvm::Value* buildString(llvm::Value* len, llvm::Value* data, CodeGenContext& ctx);
// 调用返回 malloc 缓冲区、末参为 int32_t* out_len 的运行时函数，结果登记为拥有型临时值
llvm::Value* callStringFn(const std::string& name, std::vector<llvm::Value*> args, CodeGenContext& ctx);
llvm::Value* emitStringConcat(llvm::Value* lhs, llvm::Value* rhs, CodeGenContext& ctx);
// 深拷贝：返回独立缓冲区，不登记
llvm::Value* emitStringDeepCopy(llvm::Value* str, CodeGenContext& ctx);

// 创建容器 / channel，元素所有权类别由类型参数决定
llvm::Value* createContainer(const TypeInfo& type, CodeGenContext& ctx);
// new 使用的扫描函数与终结函数（用户析构 + 释放字段资源），没有必要时返回空指针常量
llvm::Constant* getClassScanFn(const std::string& className, CodeGenContext& ctx);
llvm::Constant* getClassFinalizer(const std::string& className, CodeGenContext& ctx);
// 为新分配的堆对象创建容器字段
void emitInitHeapFields(llvm::Value* obj, const std::string& className, CodeGenContext& ctx);

// ===== 容器运行时函数 =====
// 声明所有容器运行时函数 (vlang_vector_*, vlang_map_*)
void ensureContainerRuntimeDeclared(CodeGenContext& ctx);
// 计算 TypeInfo 对应的 LLVM 类型的字节大小
uint64_t getTypeAllocSize(const TypeInfo& typeInfo, CodeGenContext& ctx);
// 获取 map key type tag (VLANG_KEY_INT=0, VLANG_KEY_FLOAT=1, VLANG_KEY_STRING=2)
int32_t getMapKeyTypeTag(const TypeInfo& keyType);
// 容器的元素类型（map 为值类型）与 map 的键类型
TypeInfo containerElemType(const TypeInfo& container);
TypeInfo containerKeyType(const TypeInfo& container);
// 下标表达式 a[...] 的元素类型
TypeInfo subscriptElemType(const TypeInfo& base);

// ===== GC 运行时函数 =====
// 声明所有 GC 运行时函数 (vlang_gc_*)
void ensureGCRuntimeDeclared(CodeGenContext& ctx);

// ===== GC 根栈内联操作 =====
// 将 alloca 地址入栈（替代 vlang_gc_add_root 函数调用）
void emitInlineRootPush(llvm::Value* allocaAddr, CodeGenContext& ctx);
// 根栈弹出一个条目（替代 vlang_gc_remove_root 函数调用）
void emitInlineRootPop(CodeGenContext& ctx);


static inline bool hasBlockTerminator(const llvm::BasicBlock* bb) {
#if LLVM_VERSION_MAJOR >= 23
    return bb && bb->hasTerminator();
#else
    return bb && bb->getTerminator() != nullptr;
#endif
}
