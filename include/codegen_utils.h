#pragma once
#include <set>
#include "ast.h"
#include <functional>
#include <map>
#include <unordered_map>
#include <unordered_set>

// 枚举类型的所有合法整数取值（用于运行期整数到枚举的显式转换校验）
extern std::unordered_map<std::string, std::vector<int64_t>> enumValidValues;
llvm::Value* emitEnumCast(const ASTNode& node, const SymbolInfo* enumSym, const ArgList* args, CodeGenContext& ctx);

// 带负载枚举布局元数据
struct TaggedEnumVariantLayout {
    std::string name;
    uint32_t tag = 0;
    std::vector<std::pair<std::string, TypeInfo>> fields;
    llvm::StructType* payloadStructTy = nullptr;
};
struct TaggedEnumLayout {
    std::string name;
    std::vector<TaggedEnumVariantLayout> variants;
    llvm::StructType* enumStructTy = nullptr;
    uint64_t payloadSize = 0;
    uint64_t payloadAlign = 1;
};
extern std::unordered_map<std::string, TaggedEnumLayout> taggedEnumLayouts;
bool isTaggedEnumType(const TypeInfo& type);
llvm::StructType* getTaggedEnumStructType(const std::string& enumName, llvm::LLVMContext& ctx);

// struct / union 元数据
extern std::unordered_set<std::string> structTypeNames; // struct 与 union 均为值类型（pointerLevel == 0）
extern std::unordered_set<std::string> unionTypeNames;
extern std::unordered_map<std::string, bool> structPackedMap;
extern std::unordered_map<std::string, uint64_t> structAlignMap;
llvm::Value* emitStructZeroInit(const ASTNode& node, const std::string& structName, CodeGenContext& ctx);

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
// 函数值：对闭包对象的引用，typeParams 依次为返回类型与各形参类型
TypeInfo makeFuncType(const TypeInfo& returnType, const std::vector<TypeInfo>& params);
bool isTupleType(const TypeInfo& type);
bool isFuncValueType(const TypeInfo& type);
// extern "C" func(...) -> R：C 函数指针（不是闭包）；kind 为 RawPtr、className 为 "cfunc"，typeParams 为 [R, 参数...]
TypeInfo makeCFuncType(const TypeInfo& returnType, const std::vector<TypeInfo>& params);
bool isCFuncType(const TypeInfo& type);
llvm::FunctionType* cFunctionType(const TypeInfo& type, CodeGenContext& ctx);
void addCExtAttrs(const TypeInfo& type, llvm::CallInst* call);
llvm::Value* emitCFuncValue(const ASTNode& node, const Expr* expr, const TypeInfo& type, CodeGenContext& ctx, bool& handled);
bool isErrorType(const TypeInfo& type); // error 或其子类的引用

// ===== 继承 =====
bool isSubclassOf(const std::string& derived, const std::string& base); // 含相同的类
// 处于继承关系中的类：方法调用按对象的实际类型分派
bool isPolymorphic(const std::string& className);
// 该构造函数由哪个类提供：类自身没有定义任何构造函数时沿用父类的；没有匹配项时返回空串
std::string ctorOwner(const std::string& className, size_t paramCount);
// 对象的方法表（类型描述符的 methods）。checkNil：obj 可能为空，此时得到静态类型的方法表
llvm::Value* emitVTable(llvm::Value* obj, const std::string& staticClass, bool checkNil, CodeGenContext& ctx);
// 类的类型描述符 VlangType（见 runtime/vlang_abi.h）
llvm::Constant* getClassType(const std::string& className, CodeGenContext& ctx);
llvm::StructType* vlangTypeStruct(CodeGenContext& ctx);
// 对象引用之前 8 字节处的类型描述符
llvm::Value* emitObjectType(llvm::Value* obj, CodeGenContext& ctx);
// 反射信息 { 类名, 字段数, 字段名表, 方法数, 方法名表 }，由类型描述符的 reflect 引用
llvm::StructType* classInfoType(CodeGenContext& ctx);
// 分配对象（字段为零，引用计数为 1）
llvm::Value* emitNewObject(const std::string& className, CodeGenContext& ctx);
// 访问对象成员之前检查 nil
// what: the message after the source position (nullptr: accessing a member of nil)
void emitNilCheck(llvm::Value* obj, const ASTNode& node, CodeGenContext& ctx, const char* what = nullptr);
// 容器元素（及 map 键）的类型描述符
llvm::Constant* elemDescriptor(const TypeInfo& type, CodeGenContext& ctx);
// 类型可能经由强引用回到自身（需要环回收追踪）
bool mayCycle(const TypeInfo& type);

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
// origin 与 name 用于调试信息：函数在源码中的位置和在调试器里显示的名字
// 增量编译：生成了函数体的函数属于哪个源文件（fileId）。没有记录的定义是各文件共用的辅助代码
extern std::map<const llvm::GlobalValue*, int> globalOwners;
// 每个源文件各自的编号（闭包、spawn），让一个文件的改动不影响其他文件生成的名字
int nextFileCounter(const std::string& kind, int fileId);

// llvm_clone.cpp（不带 RTTI 编译）
llvm::Function* vlangCloneFunction(llvm::Function* f);
void emitFunctionBody(CodeGenContext& ctx, llvm::Function* function, const TypeInfo& returnType,
                      const std::function<void()>& body, const ASTNode* origin = nullptr, const std::string& name = "",
                      bool coroutine = false);
// 返回类型对应的 LLVM 类型；void 为 LLVM void
llvm::Type* returnLLVMType(const TypeInfo& type, CodeGenContext& ctx);

// 在当前函数入口块分配栈空间（循环体内的变量不会让栈持续增长）
llvm::AllocaInst* createEntryAlloca(CodeGenContext& ctx, llvm::Type* type, const llvm::Twine& name = "");
// 取得（必要时声明）运行时函数
llvm::FunctionCallee runtimeFn(CodeGenContext& ctx, const std::string& name,
                               llvm::Type* ret, llvm::ArrayRef<llvm::Type*> args);

// ===== 类型分类 =====
TypeInfo arrayElemType(const TypeInfo& type);
bool isSpanType(const TypeInfo& type);
TypeInfo spanElemType(const TypeInfo& type);
llvm::StructType* vlangSpanType(llvm::LLVMContext& ctx);
bool isRawPtrType(const TypeInfo& type);
TypeInfo rawPtrElemType(const TypeInfo& type);
bool isStringType(const TypeInfo& type);
bool isContainerType(const TypeInfo& type);
bool isSyncType(const TypeInfo& type);

// ===== simd<T, N>（src/simd.cpp） =====
bool isSimdType(const TypeInfo& type);
TypeInfo simdElemType(const TypeInfo& type);
TypeInfo makeSimdType(const TypeInfo& elem, int lanes);
TypeInfo simdMaskType(int lanes);
llvm::Type* simdLLVMType(const TypeInfo& type, llvm::LLVMContext& ctx);
std::string simdTypeProblem(const TypeInfo& type);
TypeInfo simdResultType(const TypeInfo& lhs, const TypeInfo& rhs);
TypeInfo simdMethodType(const MethodCallExpr& call, const TypeInfo& type);
std::string simdOperandProblem(const std::string& op, const TypeInfo& lhs, const TypeInfo& rhs);
// simd<T>：可伸缩向量，lanes 为 -(128 / T 的位宽)，即 LLVM 的 <vscale x k x T>
bool isScalableSimd(const TypeInfo& type);
bool containsScalableSimd(const TypeInfo& type);
int scalableSimdLanes(const TypeInfo& elem); // 0：T 不能做可伸缩向量的元素
llvm::ElementCount simdCount(const TypeInfo& type);

// ===== CPU 扩展（@target_feature、cpu.has） =====
struct CpuFeature {
    const char* name;
    const char* arch;     // riscv64、aarch64、x86_64
    int id;               // 与运行时 vlang_cpu_has 的编号一致
    const char* llvm;     // LLVM 的 target-features
    const char* implies;  // 隐含的另一个扩展（逗号分隔），可为空
    bool scalable;        // 有它就能用 simd<T>
};
const CpuFeature* findCpuFeature(const std::string& name);
const CpuFeature* findCpuFeatureById(int id);
std::string cpuFeatureProblem(const std::string& name); // 对当前目标架构不可用时返回原因
std::string cpuFeatureNames();                           // 当前架构可用的扩展名，用于报错
// 加上隐含的扩展和目标架构总有的扩展（AArch64 的 neon）
std::set<std::string> cpuFeatureClosure(const std::vector<std::string>& names);
bool cpuFeaturesAllowScalable(const std::set<std::string>& features);

// ===== arch.neon、arch.rvv（src/arch_modules.cpp） =====
const char* archModuleArch(const std::string& module); // 模块所属的架构；不是这种模块时为空
void forEachArchFn(const std::string& module, const std::function<void(const std::string& name, const std::string& llvmName,
                                                                       const std::vector<TypeInfo>& params, const TypeInfo& result,
                                                                       const std::string& feature)>& visit);
llvm::Function* archWrapper(const std::string& llvmName, CodeGenContext& ctx); // 不是 arch 函数时为空
std::string llvmTargetFeatures(const std::vector<std::string>& names);
// 标了 @target_feature 的函数把局部变量提升为寄存器值：后端（比如 LLVM 18 的 SVE）不一定能把可伸缩掩码存进栈槽
void promoteFeatureLocals(llvm::Module& module);
llvm::Value* emitSimdBinary(const ASTNode& node, char op, llvm::Value* lhs, llvm::Value* rhs,
                            const TypeInfo& lhsType, const TypeInfo& rhsType, CodeGenContext& ctx);
llvm::Value* emitSimdCompare(const ASTNode& node, const std::string& op, llvm::Value* lhs, llvm::Value* rhs,
                             const TypeInfo& lhsType, const TypeInfo& rhsType, CodeGenContext& ctx);
llvm::Value* emitSimdUnary(const ASTNode& node, char op, llvm::Value* value, const TypeInfo& type, CodeGenContext& ctx);
llvm::Value* emitSimdLane(const ASTNode& node, llvm::Value* vec, const TypeInfo& type, const Expr* index, CodeGenContext& ctx);
llvm::Value* emitSimdMethod(const MethodCallExpr& call, const TypeInfo& type, CodeGenContext& ctx);
// for (i, m) in simd<T>.steps(n) 一轮的掩码与通道数（i32）：[i, n) 里最多 lanes 个；evl 时通道数是 RVV 的 vl
void simdStep(const TypeInfo& type, llvm::Value* i, llvm::Value* n, bool evl, CodeGenContext& ctx,
              llvm::Value*& mask, llvm::Value*& len);
// 接口类型的值是对象引用；类（含父类）声明了 implements 才实现接口
bool isInterfaceType(const TypeInfo& type);
llvm::Constant* interfaceId(const std::string& iface, CodeGenContext& ctx);
bool implementsInterface(const std::string& cls, const std::string& iface);
std::vector<std::string> allInterfaces(const std::string& cls);
// 声明全部运行时函数（来自 runtime_decls.inc）
void declareRuntime(CodeGenContext& ctx);
bool isAutoCreatedType(const TypeInfo& type);
bool isClassValueType(const TypeInfo& type);   // 按值存放的元组
bool isObjectRefType(const TypeInfo& type);    // 对象、error 与函数值的引用
bool isWeakType(const TypeInfo& type);
// 值为引用计数的引用：字符串、容器、对象、函数值、weak
bool isRefType(const TypeInfo& type);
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
// 取得值的所有权：临时值直接接管，借用的引用增加计数
llvm::Value* takeOwned(llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx);
// 语句结束：释放未被接管的临时值
void flushTemps(CodeGenContext& ctx);
// val 是否为本语句尚未被接管的临时值
bool isOwnedTemp(llvm::Value* val, CodeGenContext& ctx);
// 求值 val 之后还要求值 later：若 later 可能执行用户代码，保证 val 仍然有效
llvm::Value* stabilize(llvm::Value* val, const Expr* expr, bool laterMayRun, CodeGenContext& ctx);
bool mayRunCode(const Expr* expr);

// 变量写入默认值（字符串 / 指针 / 数值清零，容器新建）
void emitDefaultInit(llvm::Value* addr, const TypeInfo& type, CodeGenContext& ctx, bool createContainers = true);
// 为已初始化的变量登记 RAII 清理
void bindVariable(llvm::Value* addr, const TypeInfo& type, CodeGenContext& ctx);
// 函数形参：分配栈空间、按需取得私有副本并登记
void bindParameter(llvm::Argument& arg, SymbolInfo* symbol, const TypeInfo& type, CodeGenContext& ctx);
// 覆盖已有的值：释放旧值、写入拥有型新值；owner 为字段所属对象的指针，目标不是对象字段时为 nullptr
void emitReplace(llvm::Value* addr, llvm::Value* ownedVal, const TypeInfo& type, llvm::Value* owner, CodeGenContext& ctx);
// 把 val 转换为目标类型；不兼容时报告错误并返回 nullptr。expr 为 val 的来源，可为 nullptr
llvm::Value* convertValue(const ASTNode& node, const Expr* expr, llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx);
llvm::Value* convertValue(const ASTNode& node, const TypeInfo& source, llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx);
// 未定型浮点字面量/表达式在 f64 目标或 f64 运算中保持双精度
bool isDoubleType(const TypeInfo& type);
bool isPromotableToDouble(const Expr* expr);
llvm::Value* emitExprAsDouble(const Expr* expr, CodeGenContext& ctx);
llvm::Value* emitConvertedValue(const ASTNode& node, const Expr* expr, const TypeInfo& type, CodeGenContext& ctx, bool escapes = false);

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
                   std::vector<llvm::Value*>& out, CodeGenContext& ctx, bool runsUserCode = true,
                   const Func* callee = nullptr);
// 借用分析：fn 执行期间是否不会让调用方已有的对象失去引用（见 codegen_utils.cpp）
bool keepsCallerObjects(const Func* fn);
// 同上，对一段语句（for-in 的循环体）
bool keepsCallerObjects(const StmtList* body);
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
// 取得 expr 的值 val 的所有权：expr 是最后一次使用的局部变量时直接移走，否则 takeOwned
llvm::Value* takeOwnedFrom(const Expr* expr, llvm::Value* val, const TypeInfo& type, CodeGenContext& ctx);

// ===== 字符串 =====
llvm::Value* stringLen(llvm::Value* str, CodeGenContext& ctx);
// data 指针；空串（NULL）替换为 ""，可安全传给 C 函数
llvm::Value* stringData(llvm::Value* str, CodeGenContext& ctx);
// 字符串字面量（不朽的静态对象；空串为 NULL）
llvm::Constant* stringLiteral(const std::string& text, CodeGenContext& ctx);
// 调用返回新字符串引用的运行时函数，结果登记为拥有型临时值
llvm::Value* callStringFn(const std::string& name, std::vector<llvm::Value*> args, CodeGenContext& ctx);
llvm::Value* emitStringConcat(llvm::Value* lhs, llvm::Value* rhs, CodeGenContext& ctx);

// 创建容器 / channel（一个引用），元素的处理方式由元素类型描述符决定
llvm::Value* createContainer(const TypeInfo& type, CodeGenContext& ctx);
// 为新分配的堆对象创建容器字段
void emitInitHeapFields(llvm::Value* obj, const std::string& className, CodeGenContext& ctx);

// ===== 容器运行时函数 =====
// 声明所有容器运行时函数 (vlang_vector_*, vlang_map_*)
void ensureContainerRuntimeDeclared(CodeGenContext& ctx);
// 计算 TypeInfo 对应的 LLVM 类型的字节大小
uint64_t getTypeAllocSize(const TypeInfo& typeInfo, CodeGenContext& ctx);
// 容器的元素类型（map 为值类型）与 map 的键类型
TypeInfo containerElemType(const TypeInfo& container);
TypeInfo containerKeyType(const TypeInfo& container);
// 下标表达式 a[...] 的元素类型
TypeInfo subscriptElemType(const TypeInfo& base);

static inline bool hasBlockTerminator(const llvm::BasicBlock* bb) {
#if LLVM_VERSION_MAJOR >= 23
    return bb && bb->hasTerminator();
#else
    return bb && bb->getTerminator() != nullptr;
#endif
}
