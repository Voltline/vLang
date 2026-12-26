#!/usr/bin/env python3
"""
vlangc bindgen: C 头文件 -> vLang FFI 绑定生成器

支持从 C 头文件提取：
  - #define 整型宏常量 -> const NAME: i64 = ...;
  - enum / typedef enum -> enum Name : i32 { ... }
  - struct / typedef struct（含 __attribute__((packed)) 与定长数组字段）-> struct Name { ... }
  - typedef 别名（基本类型与 struct/enum 别名）
  - C 函数原型（含可变参数 ...、指针、void*、结构体）-> extern "C" func ...;
"""

import argparse
import os
import re
import sys
from typing import Dict, List, Optional, Set, Tuple

VLANG_KEYWORDS: Set[str] = {
    "func", "extern", "export", "let", "if", "else", "while", "for", "return",
    "nil", "int", "i8", "i16", "i32", "i64", "isize", "u8", "u16", "u32", "u64",
    "usize", "bool", "byte", "void", "float", "f32", "f64", "string", "const",
    "readonly", "class", "struct", "union", "extends", "this", "new", "delete",
    "break", "continue", "true", "false", "enum", "import", "select", "match",
    "case", "default", "vector", "map", "deque", "queue", "channel", "span",
    "rawptr", "unsafe", "asm", "spawn", "in", "weak", "defer", "sizeof",
    "alignof", "offsetof", "try", "as", "type", "pub",
}


def sanitize_ident(name: str) -> str:
    name = name.strip()
    if not name:
        return "arg"
    if name in VLANG_KEYWORDS:
        return name + "_"
    return name


def strip_comments(src: str) -> str:
    # 保留换行以维持结构
    out: List[str] = []
    i = 0
    n = len(src)
    in_str = False
    in_chr = False
    while i < n:
        c = src[i]
        if in_str:
            out.append(c)
            if c == "\\" and i + 1 < n:
                out.append(src[i + 1])
                i += 2
                continue
            if c == '"':
                in_str = False
            i += 1
        elif in_chr:
            out.append(c)
            if c == "\\" and i + 1 < n:
                out.append(src[i + 1])
                i += 2
                continue
            if c == "'":
                in_chr = False
            i += 1
        elif c == '"':
            in_str = True
            out.append(c)
            i += 1
        elif c == "'":
            in_chr = True
            out.append(c)
            i += 1
        elif c == "/" and i + 1 < n and src[i + 1] == "/":
            i += 2
            while i < n and src[i] != "\n":
                i += 1
        elif c == "/" and i + 1 < n and src[i + 1] == "*":
            i += 2
            while i + 1 < n and not (src[i] == "*" and src[i + 1] == "/"):
                if src[i] == "\n":
                    out.append("\n")
                i += 1
            i += 2
        else:
            out.append(c)
            i += 1
    return "".join(out)


def clean_int_macro_expr(expr: str) -> Optional[str]:
    expr = expr.strip()
    if not expr:
        return None
    # 去掉整数后缀 (U, UL, ULL, L, LL)
    expr = re.sub(r"\b(0[xX][0-9a-fA-F]+|\d+)[uUlL]+\b", r"\1", expr)
    # 仅接受纯整数常量或简单整数表达式
    if re.fullmatch(r"[0-9a-fA-FxX\s()+\-*/|&^~<>]+", expr):
        # 排除空括号或仅操作符
        if re.search(r"\d", expr):
            return expr
    return None


SCALAR_TYPES = {"bool", "byte", "i8", "u8", "i16", "u16", "i32", "u32", "i64", "u64", "isize", "usize", "f32", "f64"}


class BindgenState:
    def __init__(self) -> None:
        self.typedefs: Dict[str, str] = {}
        self.fnptr_typedefs: Dict[str, str] = {}  # 函数指针 typedef -> extern "C" func(...) -> R
        self.known_structs: Set[str] = set()
        self.known_enums: Set[str] = set()
        self.emitted_consts: Set[str] = set()
        self.emitted_enums: Set[str] = set()
        self.emitted_structs: Set[str] = set()
        self.emitted_funcs: Set[str] = set()
        self.consts_out: List[str] = []
        self.enums_out: List[str] = []
        self.structs_out: List[str] = []
        self.funcs_out: List[str] = []

    def map_type(self, raw: str) -> str:
        t = raw.strip()
        # 移除常见限定符与属性
        t = re.sub(r"__attribute__\s*\(\([^)]*\)\)", "", t)
        t = re.sub(r"\b(const|volatile|restrict|__restrict|__restrict__|register|extern|inline|__inline__)\b", "", t)
        t = re.sub(r"\s+", " ", t).strip()

        # 统计指针层级
        ptr_level = 0
        while t.endswith("*"):
            ptr_level += 1
            t = t[:-1].strip()
            t = re.sub(r"\b(const|volatile|restrict|__restrict)\b", "", t).strip()

        # 去掉 struct / enum / union 前缀
        is_struct_ref = False
        m = re.match(r"^(struct|enum|union)\s+([A-Za-z_]\w*)$", t)
        if m:
            kind, ident = m.group(1), m.group(2)
            t = ident
            if kind == "struct":
                is_struct_ref = True

        if t in self.fnptr_typedefs:
            res = self.fnptr_typedefs[t]
            for _ in range(ptr_level):
                res = f"rawptr<{'void' if res.startswith('extern') else res}>"
            return res

        # 查 typedef 映射（最多展开 8 层避免循环）
        for _ in range(8):
            if t in self.typedefs:
                mapped = self.typedefs[t]
                while mapped.endswith("*"):
                    ptr_level += 1
                    mapped = mapped[:-1].strip()
                t = mapped
            else:
                break

        base = self._map_base_type(t, is_struct_ref)
        if ptr_level == 0:
            return base
        # C char* / const char* -> rawptr<byte>, void* -> rawptr<void>
        if ptr_level == 1:
            if base == "u8" and t in ("char", "unsigned char"):
                return "rawptr<byte>"
            return f"rawptr<{base}>"
        # 多级指针统一映射为 rawptr<void>（或嵌套 rawptr）
        res = base
        for _ in range(ptr_level):
            res = f"rawptr<{res}>"
        return res

    def fnptr_type(self, ret_raw: str, params_raw: str) -> str:
        """C 函数指针 R (*)(params) -> extern "C" func(...) -> R；类型不能表示时退回 rawptr<void>。"""
        ret = self.map_type(ret_raw)
        params, variadic = self._parse_params(params_raw)
        if params is None or variadic:
            return "rawptr<void>"
        types = [p.split(": ", 1)[1] for p in params]

        def ok(t: str, is_ret: bool) -> bool:
            if t == "void":
                return is_ret
            return (t in SCALAR_TYPES or t.startswith("rawptr<") or t.startswith('extern "C" func')
                    or t in self.known_enums)

        if not ok(ret, True) or not all(ok(t, False) for t in types):
            return "rawptr<void>"
        return f'extern "C" func({", ".join(types)}) -> {ret}'

    def _map_base_type(self, t: str, is_struct_ref: bool) -> str:
        norm = re.sub(r"\s+", " ", t).strip()
        table = {
            "void": "void",
            "bool": "bool",
            "_Bool": "bool",
            "char": "byte",
            "signed char": "i8",
            "unsigned char": "u8",
            "int8_t": "i8",
            "uint8_t": "u8",
            "short": "i16",
            "short int": "i16",
            "signed short": "i16",
            "unsigned short": "u16",
            "unsigned short int": "u16",
            "int16_t": "i16",
            "uint16_t": "u16",
            "int": "i32",
            "signed": "i32",
            "signed int": "i32",
            "unsigned": "u32",
            "unsigned int": "u32",
            "int32_t": "i32",
            "uint32_t": "u32",
            "long": "i64",
            "long int": "i64",
            "signed long": "i64",
            "long long": "i64",
            "long long int": "i64",
            "signed long long": "i64",
            "int64_t": "i64",
            "unsigned long": "u64",
            "unsigned long int": "u64",
            "unsigned long long": "u64",
            "unsigned long long int": "u64",
            "uint64_t": "u64",
            "size_t": "usize",
            "uintptr_t": "usize",
            "ssize_t": "isize",
            "ptrdiff_t": "isize",
            "intptr_t": "isize",
            "off_t": "i64",
            "pid_t": "i32",
            "uid_t": "u32",
            "gid_t": "u32",
            "mode_t": "u32",
            "time_t": "i64",
            "float": "f32",
            "double": "f64",
        }
        if norm in table:
            return table[norm]
        if norm in self.known_structs or norm in self.known_enums:
            return norm
        if is_struct_ref:
            # 未定义的不透明 struct，指针场景下按 void 处理
            return "void"
        # 未知 typedef 兜底为 usize / void
        return "void"

    def parse_header(self, src: str) -> None:
        cleaned = strip_comments(src)

        # 1. 提取 #define 整数常量（处理续行符）
        joined = re.sub(r"\\\n", " ", cleaned)
        for line in joined.splitlines():
            m = re.match(r"^\s*#\s*define\s+([A-Za-z_]\w*)\s+(.+)$", line)
            if m:
                name, val = m.group(1), m.group(2).strip()
                # 排除带参宏和保护宏（无值已被 + 排除）
                if name.endswith("_H") or name.endswith("_H_"):
                    continue
                expr = clean_int_macro_expr(val)
                if expr is not None and name not in self.emitted_consts:
                    self.emitted_consts.add(name)
                    self.consts_out.append(f"pub const {sanitize_ident(name)}: i64 = {expr};")

        # 去掉所有预处理指令行，准备解析 C 声明
        no_pp_lines = [ln for ln in joined.splitlines() if not re.match(r"^\s*#", ln)]
        body = "\n".join(no_pp_lines)
        # 移除 extern "C" { ... } 包装
        body = re.sub(r'extern\s+"C"\s*\{', "", body)
        body = re.sub(r"__extension__", "", body)

        # 2. 函数指针 typedef: typedef R (*name)(params);
        for m in re.finditer(r"\btypedef\s+([^;{}()]+?)\s*\(\s*\*\s*([A-Za-z_]\w*)\s*\)\s*\(([^;{}]*)\)\s*;", body):
            self.fnptr_typedefs[m.group(2)] = self.fnptr_type(m.group(1), m.group(3))
        # 提取简单 typedef 别名（不含花括号）
        for m in re.finditer(r"\btypedef\s+([^{};]+?)\s+([A-Za-z_]\w*)\s*;", body):
            lhs = m.group(1).strip()
            alias = m.group(2).strip()
            if "(" in lhs or ")" in lhs:
                # 函数指针 typedef -> 映射为 void*
                self.typedefs[alias] = "void*"
                continue
            self.typedefs[alias] = lhs

        # 3. 提取 enum / typedef enum
        enum_pat = re.compile(
            r"(typedef\s+)?enum\s*([A-Za-z_]\w*)?\s*\{([^{}]*)\}\s*([A-Za-z_]\w*)?\s*;",
            re.S,
        )
        anon_enum_idx = 0
        for m in enum_pat.finditer(body):
            tag = m.group(2)
            items_raw = m.group(3)
            alias = m.group(4)
            name = alias or tag
            if not name:
                anon_enum_idx += 1
                name = f"AnonEnum{anon_enum_idx}"
            if name in self.emitted_enums:
                continue
            variants: List[str] = []
            for item in items_raw.split(","):
                item = item.strip()
                if not item:
                    continue
                if "=" in item:
                    vname, vval = item.split("=", 1)
                    vexpr = clean_int_macro_expr(vval)
                    if vexpr is not None:
                        variants.append(f"    {sanitize_ident(vname.strip())} = {vexpr}")
                    else:
                        variants.append(f"    {sanitize_ident(vname.strip())}")
                else:
                    variants.append(f"    {sanitize_ident(item)}")
            if variants:
                self.emitted_enums.add(name)
                self.known_enums.add(name)
                if tag and alias and tag != alias:
                    self.typedefs[tag] = alias
                self.enums_out.append(f"pub enum {name} : i32 {{\n" + ",\n".join(variants) + "\n}")

        # 4. 提取 struct / union（含 typedef struct / typedef union）
        struct_pat = re.compile(
            r"(typedef\s+)?(struct|union)\s*(?:__attribute__\s*\(\([^)]*\)\)\s*)?([A-Za-z_]\w*)?\s*\{([^{}]*)\}\s*(__attribute__\s*\(\([^)]*\)\))?\s*([A-Za-z_]\w*)?\s*;",
            re.S,
        )
        for m in struct_pat.finditer(body):
            full = m.group(0)
            kind = m.group(2)
            tag = m.group(3)
            fields_raw = m.group(4)
            alias = m.group(6)
            name = alias or tag
            if not name or name in self.emitted_structs:
                continue
            packed = "packed" in full
            self.known_structs.add(name)
            if tag and alias and tag != alias:
                self.typedefs[tag] = alias
            field_lines: List[str] = []
            ok = True
            for decl in fields_raw.split(";"):
                decl = decl.strip()
                if not decl:
                    continue
                # 跳过位域或函数指针字段时用降级处理
                if ":" in decl:
                    ok = False
                    break
                if "(" in decl and ")" in decl:
                    # 函数指针字段 R (*name)(params) -> extern "C" func(...) -> R
                    fm = re.match(r"^(.+?)\(\s*\*\s*([A-Za-z_]\w*)\s*\)\s*\((.*)\)$", re.sub(r"\s+", " ", decl))
                    if fm:
                        ftype = self.fnptr_type(fm.group(1), fm.group(3))
                        field_lines.append(f"    let {sanitize_ident(fm.group(2))}: {ftype};")
                    continue
                # 匹配定长数组字段: type name[N]
                arr_m = re.match(r"^(.+?)\s+([A-Za-z_]\w*)\s*\[\s*(\d+)\s*\]$", decl)
                if arr_m:
                    ftype = self.map_type(arr_m.group(1))
                    fname = sanitize_ident(arr_m.group(2))
                    flen = arr_m.group(3)
                    field_lines.append(f"    let {fname}: [{flen}]{ftype};")
                    continue
                # 普通字段（可能含 * 粘连在字段名前）
                fm = re.match(r"^(.+?[\s*])([A-Za-z_]\w*)$", decl)
                if not fm:
                    ok = False
                    break
                ftype = self.map_type(fm.group(1))
                fname = sanitize_ident(fm.group(2))
                if ftype == "void":
                    ok = False
                    break
                field_lines.append(f"    let {fname}: {ftype};")
            if ok and field_lines:
                self.emitted_structs.add(name)
                prefix = "pub @packed\n" if (packed and kind == "struct") else "pub "
                self.structs_out.append(f"{prefix}{kind} {name} {{\n" + "\n".join(field_lines) + "\n}")

        # 5. 移除 struct/enum/union 花括号块与函数体，再提取顶层函数原型
        stripped = self._strip_brace_blocks(body)
        for stmt in stripped.split(";"):
            stmt = re.sub(r"\s+", " ", stmt).strip()
            if not stmt or stmt.startswith("typedef ") or stmt.startswith("static "):
                continue
            if "(" not in stmt or not stmt.endswith(")"):
                continue
            # 跳过全局函数指针变量声明: extern void (*vlang_panic_handler)(const char*);
            if re.match(r"^[^(]*\(\s*\*\s*[A-Za-z_]\w*\s*\)\s*\(", stmt):
                continue
            # 跳过宏或属性干扰
            stmt = re.sub(r"__attribute__\s*\(\([^)]*\)\)", "", stmt).strip()
            fn_m = re.match(r"^(.+?[\s*])([A-Za-z_]\w*)\s*\((.*)\)$", stmt)
            if not fn_m:
                continue
            ret_raw, fn_name, params_raw = fn_m.group(1).strip(), fn_m.group(2).strip(), fn_m.group(3).strip()
            if fn_name in self.emitted_funcs or fn_name.startswith("__"):
                continue
            ret_type = self.map_type(ret_raw)
            params_out, is_variadic = self._parse_params(params_raw)
            if params_out is None:
                continue
            self.emitted_funcs.add(fn_name)
            plist = ", ".join(params_out)
            if is_variadic:
                plist = (plist + ", ...") if plist else "..."
            self.funcs_out.append(f'pub extern "C" func {sanitize_ident(fn_name)}({plist}) -> {ret_type};')

    def _strip_brace_blocks(self, text: str) -> str:
        out: List[str] = []
        depth = 0
        for ch in text:
            if ch == "{":
                depth += 1
            elif ch == "}":
                if depth > 0:
                    depth -= 1
                    if depth == 0:
                        out.append(";")
            elif depth == 0:
                out.append(ch)
        return "".join(out)

    def _parse_params(self, raw: str) -> Tuple[Optional[List[str]], bool]:
        raw = raw.strip()
        if not raw or raw == "void":
            return [], False
        parts = self._split_top_level_commas(raw)
        params: List[str] = []
        variadic = False
        for idx, p in enumerate(parts):
            p = p.strip()
            if p == "...":
                variadic = True
                continue
            # 函数指针参数: ret (*name)(...)
            fp_m = re.match(r"^(.+?)\(\s*\*\s*([A-Za-z_]\w*)?\s*\)\s*\((.*)\)$", re.sub(r"\s+", " ", p))
            if fp_m:
                pname = sanitize_ident(fp_m.group(2) or f"cb{idx}")
                params.append(f"{pname}: {self.fnptr_type(fp_m.group(1), fp_m.group(3))}")
                continue
            # 数组参数退化为指针: type name[]
            arr_m = re.match(r"^(.+?)\s+([A-Za-z_]\w*)\s*\[[^\]]*\]$", p)
            if arr_m:
                ptype = self.map_type(arr_m.group(1) + "*")
                pname = sanitize_ident(arr_m.group(2))
                params.append(f"{pname}: {ptype}")
                continue
            # 具名参数 vs 匿名参数
            nm = re.match(r"^(.+?[\s*])([A-Za-z_]\w*)$", p)
            if nm:
                cand_type = nm.group(1).strip()
                cand_name = nm.group(2).strip()
                # 防止把 `unsigned int` / `const char` / `struct Foo` 错拆成类型+名字
                if cand_name in ("int", "char", "short", "long", "double", "float", "void", "signed", "unsigned") or cand_type in ("struct", "enum", "union", "const", "volatile", "unsigned", "signed"):
                    ptype = self.map_type(p)
                    pname = f"arg{idx}"
                else:
                    ptype = self.map_type(cand_type)
                    pname = sanitize_ident(cand_name)
            else:
                ptype = self.map_type(p)
                pname = f"arg{idx}"
            if ptype == "void":
                return None, False
            params.append(f"{pname}: {ptype}")
        return params, variadic

    @staticmethod
    def _split_top_level_commas(s: str) -> List[str]:
        res: List[str] = []
        cur: List[str] = []
        depth = 0
        for ch in s:
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
            if ch == "," and depth == 0:
                res.append("".join(cur))
                cur = []
            else:
                cur.append(ch)
        if cur:
            res.append("".join(cur))
        return res

    def render(self, header_name: str) -> str:
        sections: List[str] = [f"// Generated by vlangc bindgen from {header_name}\n"]
        if self.consts_out:
            sections.append("// Constants\n" + "\n".join(self.consts_out) + "\n")
        if self.enums_out:
            sections.append("// Enums\n" + "\n\n".join(self.enums_out) + "\n")
        if self.structs_out:
            sections.append("// Structs\n" + "\n\n".join(self.structs_out) + "\n")
        if self.funcs_out:
            sections.append("// Functions\n" + "\n".join(self.funcs_out) + "\n")
        return "\n".join(sections)


def main() -> int:
    ap = argparse.ArgumentParser(prog="vlangc bindgen", description="Generate vLang FFI bindings from C headers")
    ap.add_argument("header", help="Input C header file (.h)")
    ap.add_argument("-o", "--output", help="Output .vl file (default: stdout)")
    args = ap.parse_args()

    if not os.path.isfile(args.header):
        sys.stderr.write(f"vlangc bindgen: 无法打开头文件: {args.header}\n")
        return 1

    with open(args.header, "r", encoding="utf-8", errors="replace") as f:
        src = f.read()

    state = BindgenState()
    state.parse_header(src)
    output = state.render(os.path.basename(args.header))

    if args.output:
        with open(args.output, "w", encoding="utf-8") as f:
            f.write(output)
    else:
        sys.stdout.write(output)
    return 0


if __name__ == "__main__":
    sys.exit(main())
