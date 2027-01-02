#pragma once
#include <iostream>
#include <string>
#include <vector>
#include <unordered_map>
#include <llvm/IR/Function.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Type.h>

enum class SymbolKind {
    Int,
    Float,
    String,
    Enum,
    Array,
    Pointer,
    Class,
    Vector,
    Map,
    Deque,
    Queue,
    Channel,
    Weak,       // weak T：typeParams[0] 为 T
    Span,       // span<T> / span<readonly T>：只借用视图，typeParams[0] 为 T
    RawPtr,     // rawptr<T>：unsafe 裸指针，typeParams[0] 为 T
    Sync,       // 同步类型：className 为 atomic / mutex / rwlock / condvar / once / cancel_token；
                // atomic、mutex<T>、rwlock<T> 的 typeParams[0] 为 T
    Function,
    Program,
    Invalid,
    TypeAlias,  // 泛型实例里的类型参数，returnType 为代入的类型
    Simd,       // simd<T, N>：N 个 T 的定长向量，按值存放；typeParams[0] 为 T，lanes 为 N
};

const char* const SymbolName[] {
    "Int", "Float", "String", "Enum", "Array", "Pointer", "Class", "Vector", "Map", "Deque", "Queue", "Channel", "Weak", "Span", "RawPtr", "Sync", "Function", "Program", "Invalid", "TypeAlias", "Simd"
};

struct TypeInfo
{
    SymbolKind kind; // 类型类别
    std::vector<int> dims; // 数组维度
    int pointerLevel; // 指针层级
    bool isFloat; // 是否为浮点类型
    std::string className; // 类名（仅用于类/类指针类型）
    std::vector<TypeInfo> typeParams; // 泛型参数（vector<int> → [Int], map<string,int> → [String, Int]）
    int channelCapacity = 0; // channel 缓冲区容量（0 = 无缓冲，同步 rendezvous）
    int lanes = 0;           // simd<T, N> 的通道数 N
    int intBits = 32;        // 整数位宽：1=bool, 8=i8/u8/byte, 16=i16/u16, 32=i32/u32/int, 64=i64/u64/isize/usize
    bool isUnsigned = false; // 是否为无符号整数（bool, byte/u8, u16, u32, u64, usize）
    int floatBits = 32;      // 浮点位宽：32=float/f32, 64=f64
    bool isConst = false;    // 编译期常量修饰（const）
    bool isReadonly = false; // 运行期只读修饰（readonly）
    bool isVoid = false;     // 是否为 void 返回类型
    bool isInferred = false; // 是否由 let x = expr 省略类型待推断

    TypeInfo();
    TypeInfo(SymbolKind kind, std::vector<int> dims, int pointerLevel = 0, bool isFloat = false, std::string className = "");
};
struct Func;
struct ClassDecl;
struct ParamList;

struct SymbolInfo
{
    SymbolKind kind;
    std::string name;                   // 对应ident节点的name
    std::vector<int> dimensions;        // 展平后的数组维度信息
    std::vector<TypeInfo> paramTypes;   // 函数参数类型信息
    std::vector<std::string> paramNames; // 内置函数的参数名（补全和签名提示用）；其他函数的名字在 funcDef 里
    const ClassDecl* genericClass = nullptr; // 泛型 class/struct 的模板
    const ClassDecl* instanceOf = nullptr;   // 实例中注入的类名（不带类型实参时指实例本身）所属的模板
    const Func* funcDef = nullptr;      // 函数定义指针（用于闭包捕获）
    llvm::Value* value = nullptr;       // LLVM变量或函数指针
    llvm::Value* addr = nullptr;        // LLVM变量栈地址
    llvm::Value* owner = nullptr;       // 变量存放在堆对象中时（匿名函数的捕获变量）所属的对象
    bool isFuncParam = false;           // 是否为函数参数(影响数组访问)
    std::string llvmName = "";               // LLVM中的唯一名字
    int pointerLevel = 0;               // 指针层级
    bool isFloat = false;               // 浮点标识
    int intBits = 32;                   // 整数位宽（同 TypeInfo::intBits）
    bool isUnsigned = false;            // 无符号整数标识
    int floatBits = 32;                 // 浮点位宽（32 / 64）
    std::string className;              // 类名（用于类及类指针类型）
    TypeInfo returnType;                // 函数/方法返回类型
    bool hasDestructor = false;         // 类是否定义析构函数
    bool isAssigned = false;            // 声明之后是否被重新赋值（参数据此决定是否需要私有副本）
    bool escapes = false;               // 是否被取地址或被嵌套函数按引用捕获
    std::vector<TypeInfo> typeParams;   // 泛型参数（Vector/Map）
    int lanes = 0;                      // simd<T, N> 的 N
    // 类专用信息
    std::vector<std::pair<std::string, TypeInfo>> classFields; // 记录字段布局
    std::unordered_map<std::string, std::vector<TypeInfo>> methodParamTypes; // 方法参数类型
    std::unordered_map<std::string, const ParamList*> methodParamLists; // 方法形参（名字与默认值）
    std::unordered_map<std::string, TypeInfo> methodReturnTypes; // 方法返回类型
    bool isBuiltin = false;              // 是否为内置函数（skip arg count check for variadic builtins）
    bool isExtern = false;               // 是否为 extern C FFI 函数声明
    bool isVariadic = false;             // 是否为 C 可变参数函数 (...)
    bool isConst = false;                 // 是否为编译期常量（const / enum 值）
    bool isReadonly = false;              // 是否为运行期只读变量（readonly）
    bool hasConstValue = false;           // 是否已求得编译期常量值
    int64_t constIntValue = 0;            // 编译期整数/布尔常量值
    double constFloatValue = 0.0;         // 编译期浮点常量值
    std::string constStrValue;            // 编译期字符串常量值
    int declFileId = -1;                 // 声明位置（用于 note: 先前声明在此）
    int declLine = 0;
    int declCol = 0;
    int declEndCol = 0;
    class Scope* spanOriginScope = nullptr; // 若 span 指向局部定长数组，记录该数组的作用域以检查生命周期
    
    SymbolInfo(SymbolKind kind, const std::string& name);
    SymbolInfo(const std::string& name, const TypeInfo& type);
    SymbolInfo(const std::string& name, const Func& func);
};

// 作用域
class Scope
{
public:
    Scope(Scope* parent = nullptr);
    // 本地及上层
    SymbolInfo* lookup(const std::string& name);
    // 本地
    SymbolInfo* lookupLocal(const std::string& name);
    bool declare(const std::string& name, const SymbolInfo& info);
    // 以另一个名字引用其他作用域中的符号（导入的模块成员）
    void alias(const std::string& name, SymbolInfo* symbol);

    Scope* createChild();
    Scope* getParent() const;

    void remove(const std::string& name);
    std::vector<std::string> visibleNames() const;

    void print(int depth = 0) const;
private:
    std::unordered_map<std::string, SymbolInfo> table;
    std::unordered_map<std::string, SymbolInfo*> aliases;
    std::vector<std::unique_ptr<Scope>> children;
    Scope* parent;
};