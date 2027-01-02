#include "ast.h"
#include "codegen_utils.h"
#include "errorReporter.h"
#include <llvm/IR/Type.h>
#include <llvm/IR/DerivedTypes.h>

// ===== 字符串字面量节点 =====
StringLiteralExpr::StringLiteralExpr(const std::string& val) : value(val) {}

void StringLiteralExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "String(\"" << value << "\")" << std::endl;
}

llvm::Value* StringLiteralExpr::codeGen(CodeGenContext& ctx) const
{
    return stringLiteral(value, ctx); // 不朽的静态字符串，计数操作对其无效
}

// ===== readln 内建函数节点 =====

void ReadlnExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Readln" << std::endl;
}

llvm::Value* ReadlnExpr::codeGen(CodeGenContext& ctx) const
{
    return callStringFn("vlang_readln", {}, ctx);
}

// ===== 格式化 =====
void FormatExpr::addText(const std::string& text)
{
    parts.push_back({});
    parts.back().text = text;
}

void FormatExpr::addValue(std::unique_ptr<Expr> value, const std::string& specText)
{
    parts.push_back({});
    parts.back().value = std::move(value);
    parts.back().specText = specText;
}

void FormatExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Format" << std::endl;
    for (const auto& part : parts) {
        if (part.value) part.value->print(indent + 2);
        else std::cout << std::string(indent + 2, ' ') << "Text(\"" << part.text << "\")" << std::endl;
    }
}

bool parseFormatSpec(const std::string& text, FormatSpec& spec)
{
    size_t i = 0;
    auto number = [&](int& out) {
        const size_t start = i;
        for (out = 0; i < text.size() && isdigit(static_cast<unsigned char>(text[i])) && out < 100000; ++i) out = out * 10 + (text[i] - '0');
        return i > start;
    };
    if (i < text.size() && (text[i] == '<' || text[i] == '>')) spec.align = text[i++];
    if (i < text.size() && text[i] == '0') { spec.zero = true; ++i; }
    number(spec.width);
    if (i < text.size() && text[i] == '.') {
        ++i;
        if (!number(spec.precision)) return false;
    }
    if (i < text.size() && std::string("dxXobcfes").find(text[i]) != std::string::npos) spec.type = text[i++];
    return i == text.size();
}

// 向格式化缓冲区追加字面文本
static void emitFormatText(llvm::Value* buffer, const std::string& text, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    auto fn = runtimeFn(ctx, "vlang_fmt_text", b.getVoidTy(), { b.getPtrTy(), b.getPtrTy(), b.getInt32Ty() });
    b.CreateCall(fn, { buffer, b.CreateGlobalString(text, ".fmt"), b.getInt32(static_cast<uint32_t>(text.size())) });
}

// 向格式化缓冲区追加一个值；类型已由语义分析检查
static void emitFormatValue(llvm::Value* buffer, llvm::Value* val, const TypeInfo& type, const FormatSpec& spec, CodeGenContext& ctx)
{
    auto& b = ctx.builder;
    auto* ptr = b.getPtrTy();
    auto* i32 = b.getInt32Ty();
    llvm::Value* align = b.getInt32(static_cast<uint32_t>(spec.align));
    llvm::Value* zero = b.getInt32(spec.zero);
    llvm::Value* width = b.getInt32(static_cast<uint32_t>(spec.width));
    llvm::Value* precision = b.getInt32(static_cast<uint32_t>(spec.precision));
    llvm::Value* kind = b.getInt32(static_cast<uint32_t>(spec.type));
    if (isStringType(type)) {
        b.CreateCall(runtimeFn(ctx, "vlang_fmt_str", b.getVoidTy(), { ptr, ptr, i32, i32, i32 }),
                     { buffer, val, align, width, precision });
    } else if (val->getType()->isPointerTy()) {
        b.CreateCall(runtimeFn(ctx, "vlang_fmt_ptr", b.getVoidTy(), { ptr, ptr, i32, i32 }), { buffer, val, align, width });
    } else if (val->getType()->isFloatingPointTy() || spec.type == 'f' || spec.type == 'e') {
        llvm::Value* wide = val->getType()->isDoubleTy() ? val
            : val->getType()->isFloatTy() ? b.CreateFPExt(val, b.getDoubleTy())
            : (type.isUnsigned || val->getType()->getIntegerBitWidth() < 32)
                ? b.CreateUIToFP(val, b.getDoubleTy()) : b.CreateSIToFP(val, b.getDoubleTy());
        b.CreateCall(runtimeFn(ctx, "vlang_fmt_float", b.getVoidTy(), { ptr, b.getDoubleTy(), i32, i32, i32, i32, i32 }),
                     { buffer, wide, kind, align, zero, width, precision });
    } else if (val->getType()->isIntegerTy(1) || (type.kind == SymbolKind::Int && type.intBits == 1)) {
        b.CreateCall(runtimeFn(ctx, "vlang_fmt_bool", b.getVoidTy(), { ptr, i32, i32, i32 }),
                     { buffer, castValueToType(val, i32, ctx), align, width });
    } else if (type.isUnsigned) {
        const uint32_t bits = val->getType()->getIntegerBitWidth();
        llvm::Value* wide = b.CreateIntCast(val, b.getInt64Ty(), false, "zext64");
        b.CreateCall(runtimeFn(ctx, "vlang_fmt_uint", b.getVoidTy(), { ptr, b.getInt64Ty(), i32, i32, i32, i32, i32 }),
                     { buffer, wide, b.getInt32(bits), kind, align, zero, width });
    } else {
        const uint32_t bits = val->getType()->getIntegerBitWidth();
        llvm::Value* wide = b.CreateIntCast(val, b.getInt64Ty(), true, "sext64");
        b.CreateCall(runtimeFn(ctx, "vlang_fmt_int", b.getVoidTy(), { ptr, b.getInt64Ty(), i32, i32, i32, i32, i32 }),
                     { buffer, wide, b.getInt32(bits), kind, align, zero, width });
    }
}

// 求值表达式列表，保证先求值的借用值在后续求值期间有效
static bool emitValueList(const std::vector<const Expr*>& exprs, std::vector<llvm::Value*>& out, CodeGenContext& ctx)
{
    for (size_t i = 0; i < exprs.size(); ++i) {
        llvm::Value* val = exprs[i]->codeGen(ctx);
        if (!val) return false;
        bool laterMayRun = false;
        for (size_t j = i + 1; j < exprs.size(); ++j) laterMayRun = laterMayRun || mayRunCode(exprs[j]);
        out.push_back(stabilize(val, exprs[i], laterMayRun, ctx));
    }
    return true;
}

static llvm::Value* newFormatBuffer(CodeGenContext& ctx)
{
    return ctx.builder.CreateCall(runtimeFn(ctx, "vlang_fmt_new", ctx.builder.getPtrTy(), {}), {}, "fmt");
}

llvm::Value* FormatExpr::codeGen(CodeGenContext& ctx) const
{
    // 全部求值之后再创建缓冲区：求值期间可能从函数中途返回（try）
    std::vector<const Expr*> exprs;
    for (const auto& part : parts) {
        if (part.value) exprs.push_back(part.value.get());
    }
    std::vector<llvm::Value*> values;
    if (!emitValueList(exprs, values, ctx)) return nullptr;
    llvm::Value* buffer = newFormatBuffer(ctx);
    size_t next = 0;
    for (const auto& part : parts) {
        if (!part.value) {
            emitFormatText(buffer, part.text, ctx);
            continue;
        }
        emitFormatValue(buffer, values[next++], evaluateExprType(part.value.get()), part.spec, ctx);
    }
    return callStringFn("vlang_fmt_end", { buffer }, ctx);
}

// ===== print / println / eprint / eprintln =====
PrintExpr::PrintExpr(std::vector<std::unique_ptr<Expr>> values, bool newline, bool toStderr)
    : values(std::move(values)), newline(newline), toStderr(toStderr) {}

void PrintExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "Print" << std::endl;
    for (const auto& value : values) value->print(indent + 2);
}

llvm::Value* PrintExpr::codeGen(CodeGenContext& ctx) const
{
    auto& b = ctx.builder;
    std::vector<const Expr*> exprs;
    for (const auto& value : values) exprs.push_back(value.get());
    std::vector<llvm::Value*> results;
    if (!emitValueList(exprs, results, ctx)) return nullptr;
    // 先拼成一段再写出：多个线程同时输出时各行不会交错
    llvm::Value* buffer = newFormatBuffer(ctx);
    for (size_t i = 0; i < results.size(); ++i) {
        if (i > 0) emitFormatText(buffer, " ", ctx);
        emitFormatValue(buffer, results[i], evaluateExprType(exprs[i]), {}, ctx);
    }
    if (newline) emitFormatText(buffer, "\n", ctx);
    b.CreateCall(runtimeFn(ctx, "vlang_fmt_print", b.getVoidTy(), { b.getPtrTy(), b.getInt32Ty() }), { buffer, b.getInt32(toStderr) });
    return b.getInt32(0);
}

// ===== 列表字面量 =====
ListExpr::ListExpr(std::vector<std::unique_ptr<Expr>> elements) : elements(std::move(elements)) {}

void ListExpr::print(int indent) const
{
    std::cout << std::string(indent, ' ') << "List" << std::endl;
    for (const auto& element : elements) element->print(indent + 2);
}

llvm::Value* ListExpr::codeGen(CodeGenContext& ctx) const
{
    if (type.kind == SymbolKind::Array) {
        const TypeInfo elem = arrayElemType(type);
        llvm::Type* arrTy = typeInfoToLLVMValueType(type, ctx.context);
        llvm::AllocaInst* arrSlot = createEntryAlloca(ctx, arrTy, "arr.lit");
        emitDefaultInit(arrSlot, type, ctx, false);
        for (size_t i = 0; i < elements.size(); ++i) {
            llvm::Value* val = emitConvertedValue(*elements[i], elements[i].get(), elem, ctx);
            if (!val) return nullptr;
            // 数组槽位不会在中途返回时释放：其后还会运行代码时不移走变量
            bool laterRun = false;
            for (size_t j = i + 1; j < elements.size(); ++j) laterRun = laterRun || mayRunCode(elements[j].get());
            val = laterRun ? takeOwned(val, elem, ctx) : takeOwnedFrom(elements[i].get(), val, elem, ctx);
            llvm::Value* elemPtr = ctx.builder.CreateGEP(arrTy, arrSlot,
                { ctx.builder.getInt64(0), ctx.builder.getInt64(static_cast<uint64_t>(i)) }, "arr.lit.elem");
            ctx.builder.CreateStore(val, elemPtr);
        }
        return trackOwned(ctx.builder.CreateLoad(arrTy, arrSlot, "arr.lit.val"), type, ctx);
    }
    const TypeInfo elem = containerElemType(type);
    if (elem.kind == SymbolKind::Invalid) {
        reportError("空列表的元素类型未知，请写明类型：let v: vector<int> = [];");
        return nullptr;
    }
    llvm::Value* list = trackOwned(createContainer(type, ctx), type, ctx);
    for (const auto& element : elements) {
        llvm::Value* val = emitConvertedValue(*element, element.get(), elem, ctx);
        if (!val) return nullptr;
        val = takeOwnedFrom(element.get(), val, elem, ctx); // list 是临时值，中途返回时连同元素一起释放
        llvm::AllocaInst* slot = createEntryAlloca(ctx, val->getType(), "list.elem");
        ctx.builder.CreateStore(val, slot);
        ctx.builder.CreateCall(ctx.module.getFunction("vlang_vector_push"), { list, slot });
    }
    return list;
}
