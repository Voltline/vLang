#!/bin/bash
# 编译 test/ 下所有用例到 LLVM IR。
# error_* 用例应当报错（退出码 1），其余应当编译成功（退出码 0）。
# 存在同名 .expected 文件的用例还会链接运行，并比对标准输出（标准输入取自同名 .input）；
# 对 error_* 用例，.expected 是报错信息中应当出现的内容。

cd "$(dirname "$0")" || exit 1

COMPILER="./vlangc"
if [ ! -x "$COMPILER" ]; then
    echo "未找到 $COMPILER，请先运行 make vlangc" >&2
    exit 1
fi

RUNTIME="./libvlangrt.a"
CLANG="$(command -v clang || command -v clang-18 || true)"
if [ -z "$CLANG" ] || [ ! -f "$RUNTIME" ]; then
    echo "运行用例需要 clang 与 $RUNTIME，请先运行 make all" >&2
    exit 1
fi

# 链接并运行，超过 60 秒视为挂死；输出差异或失败原因
# 导入 tls 或 http 的用例还要链接 OpenSSL（$VLANG_OPENSSL_DIR，或 Homebrew 的 openssl@3）
SSL_LIBS=()
for dir in "${VLANG_OPENSSL_DIR:-}/lib" /opt/homebrew/opt/openssl@3/lib /usr/local/opt/openssl@3/lib; do
    if [ -d "$dir" ]; then SSL_LIBS=(-L"$dir"); break; fi
done
SSL_LIBS+=(-lssl -lcrypto)

run_case() {
    local ll="$1" expected="$2" bin="${1%.ll}" input="${2%.expected}.input" extra=()
    [ -f "$input" ] || input=/dev/null
    if grep -qE '^import (tls|http|websocket);' "${2%.expected}.vl"; then extra=("${SSL_LIBS[@]}"); fi
    "$CLANG" -w "$ll" "$RUNTIME" "${extra[@]+"${extra[@]}"}" -lpthread -lm -o "$bin" || return 1
    perl -e 'alarm 60; exec @ARGV' "$bin" <"$input" >"$bin.out"
    local status=$?
    if [ "$status" -ne 0 ]; then
        echo "运行失败 (exit=$status)"
        return 1
    fi
    diff "$expected" "$bin.out"
}

OUT_DIR="$(mktemp -d)"
trap 'rm -rf "$OUT_DIR"' EXIT

PASS=0
FAIL=0

for f in test/*.vl; do
    name=$(basename "$f" .vl)
    expected=0
    [[ "$name" == error_* ]] && expected=1

    log=$("$COMPILER" "$f" -emit-ir -o "$OUT_DIR/$name.ll" 2>&1)
    actual=$?
    if [ "$expected" -eq 1 ]; then
        if [ -f "test/$name.expected" ] && ! grep -qF -- "$(cat "test/$name.expected")" <<<"$log"; then actual=信息不符; fi
    elif [ "$actual" -eq 0 ] && [ -f "test/$name.expected" ]; then
        log=$(run_case "$OUT_DIR/$name.ll" "test/$name.expected" 2>&1) || actual=运行
    fi

    if [ "$actual" = "$expected" ]; then
        echo "[PASS] $f"
        PASS=$((PASS + 1))
    else
        echo "[FAIL] $f (exit=$actual, 预期 $expected)"
        echo "$log"
        FAIL=$((FAIL + 1))
    fi
done

# 生命周期分区仅影响直接转移的 new 表达式，默认编译不产生新调用。
placement="$OUT_DIR/placement.ll"
if "$COMPILER" --lifetime-placement test/lifetime_placement.vl -emit-ir -o "$placement" &&
   [ "$(grep -c 'call .*@vlang_alloc_retained(' "$placement")" = 2 ] &&
   [ "$(grep -c 'call .*@vlang_alloc(' "$placement")" = 1 ] &&
   [ "$(grep -c 'call .*@vlang_alloc(' "$OUT_DIR/lifetime_placement.ll")" = 3 ] &&
   run_case "$placement" test/lifetime_placement.expected; then
    echo "[PASS] --lifetime-placement"
    PASS=$((PASS + 1))
else
    echo "[FAIL] --lifetime-placement"
    FAIL=$((FAIL + 1))
fi

# freestanding：模块只链接 libvlangrt-core.a 和宿主给的分配器；core 除 mem* 外不引用 libc
fs_ok=1
undef=$(nm -u libvlangrt-core.a 2>/dev/null | awk '$1 == "U" {print $2}' | sort -u | grep -v -x -e 'mem\(cpy\|move\|set\|cmp\)' \
        | while read -r sym; do nm --defined-only libvlangrt-core.a 2>/dev/null | grep -q " $sym$" || echo "$sym"; done)
[ -z "$undef" ] || { echo "libvlangrt-core.a 引用了 $undef"; fs_ok=0; }
if [ $fs_ok = 1 ] && "$COMPILER" --freestanding --no-alloc -c test/freestanding/kernel_mod.vl -o "$OUT_DIR/kernel_mod.o" &&
   "$CLANG" -I runtime test/freestanding/custom_alloc_host.c "$OUT_DIR/kernel_mod.o" libvlangrt-core.a -o "$OUT_DIR/kernel_mod" &&
   "$OUT_DIR/kernel_mod" > /dev/null &&
   "$COMPILER" --freestanding -c test/freestanding/format_mod.vl -o "$OUT_DIR/format_mod.o" &&
   "$CLANG" -I runtime test/freestanding/format_host.c "$OUT_DIR/format_mod.o" libvlangrt-core.a -o "$OUT_DIR/format_mod" &&
   [ "$("$OUT_DIR/format_mod")" = "$(cat test/freestanding/format_host.expected)" ]; then
    echo "[PASS] --freestanding 与 libvlangrt-core.a"
    PASS=$((PASS + 1))
else
    echo "[FAIL] --freestanding 与 libvlangrt-core.a"
    FAIL=$((FAIL + 1))
fi

# 调试信息：用 -g 编译覆盖面较广的用例，生成的调试信息必须通过 LLVM 校验（vlangc 在 -g 时校验模块）
DEBUG_CASES="test_debuginfo test_generic_class test_interface test_operator_overload test_closure test_spawn test_span_return test_struct_this_value"
debug_fail=""
for name in $DEBUG_CASES; do
    [ -f "test/$name.vl" ] || continue
    ./vlangc -g -emit-ir "test/$name.vl" -o "$OUT_DIR/$name.g.ll" >/dev/null 2>&1 || debug_fail="$debug_fail $name"
done
if [ -z "$debug_fail" ]; then
    echo "[PASS] -g 调试信息"
    PASS=$((PASS + 1))
else
    echo "[FAIL] -g 调试信息:$debug_fail"
    FAIL=$((FAIL + 1))
fi

# vlangc test：通过的目录退出码为 0；失败的测试报告错误、输出与 panic，退出码为 1
unit_ok=1
./vlangc test test/unit -run test_ > "$OUT_DIR/unit.out" 2>&1; status=$?
# test/unit 包含 fail/，其中两个测试失败
[ $status -eq 1 ] || unit_ok=0
grep -q "^ok   test/unit/strings_test.vl test_shout" "$OUT_DIR/unit.out" || unit_ok=0
grep -q "^ok   test/unit/strings_test.vl test_parse" "$OUT_DIR/unit.out" || unit_ok=0
grep -q "^FAIL test/unit/fail/broken_test.vl test_wrong" "$OUT_DIR/unit.out" || unit_ok=0
grep -q "sum: got 2, want 3" "$OUT_DIR/unit.out" || unit_ok=0
grep -q "output of the failing test" "$OUT_DIR/unit.out" || unit_ok=0
grep -q "^FAIL test/unit/fail/broken_test.vl test_panic" "$OUT_DIR/unit.out" || unit_ok=0
grep -q "FAIL：3 个通过，2 个失败" "$OUT_DIR/unit.out" || unit_ok=0
./vlangc test test/unit/strings_test.vl > "$OUT_DIR/unit2.out" 2>&1 || unit_ok=0
if [ $unit_ok -eq 1 ]; then
    echo "[PASS] vlangc test"
    PASS=$((PASS + 1))
else
    echo "[FAIL] vlangc test"; cat "$OUT_DIR/unit.out"
    FAIL=$((FAIL + 1))
fi

# vlangfmt：样例的格式化结果固定；所有测试源码格式化两次结果相同（幂等），且格式化不改变词法单元（vlangfmt 自检）
fmt_ok=1
[ -x ./vlangfmt ] || make vlangfmt >/dev/null 2>&1
./vlangfmt test/fmt/messy.vl | cmp -s - test/fmt/messy.formatted || fmt_ok=0
./vlangfmt test/fmt/messy.formatted | cmp -s - test/fmt/messy.formatted || fmt_ok=0
for f in test/*.vl test/*/*.vl; do
    case "$f" in test/error_format_unclosed.vl|test/fmt/*) continue ;; esac
    ./vlangfmt "$f" > "$OUT_DIR/fmt1.vl" 2>/dev/null || { fmt_ok=0; echo "  vlangfmt 失败: $f"; continue; }
    ./vlangfmt "$OUT_DIR/fmt1.vl" | cmp -s - "$OUT_DIR/fmt1.vl" || { fmt_ok=0; echo "  vlangfmt 不幂等: $f"; }
done
if [ $fmt_ok -eq 1 ]; then
    echo "[PASS] vlangfmt"
    PASS=$((PASS + 1))
else
    echo "[FAIL] vlangfmt"
    FAIL=$((FAIL + 1))
fi

# 增量编译：按模块缓存目标文件。没有改动时不重新编译；改了一个模块只重新编译它，结果正确
inc_ok=1
INC="$OUT_DIR/incremental"; rm -rf "$INC"; mkdir -p "$INC/src"
cp test/test_module_pub.vl "$INC/src/main.vl"; cp -R test/modules "$INC/src/"
build_inc() { VLANG_CACHE="$INC/cache" ./vlangc -v "$INC/src/main.vl" -o "$INC/app" 2>&1 | grep -o "重新编译 [0-9]* 个"; }
[ "$(build_inc)" != "重新编译 0 个" ] || inc_ok=0
[ "$(build_inc)" = "重新编译 0 个" ] || inc_ok=0
sed -i.bak 's/"b.shapes"/"b.changed"/' "$INC/src/modules/vis/b/shapes.vl"
[ "$(build_inc)" = "重新编译 1 个" ] || inc_ok=0
[ "$("$INC/app")" = "4 40 1 b.changed" ] || inc_ok=0
./vlangc -emit-interface "$INC/src/main.vl" | grep -q '"signature": "func make(x: int) -> modules.vis.a.shapes.Point"' || inc_ok=0
if [ $inc_ok -eq 1 ]; then
    echo "[PASS] 增量编译"
    PASS=$((PASS + 1))
else
    echo "[FAIL] 增量编译"
    FAIL=$((FAIL + 1))
fi

# 语言服务器：诊断、悬停、跳转到定义、文档符号、补全，以及语法错误时不退出
if python3 test/lsp/client.py ./vlangc test/lsp/sample.vl > "$OUT_DIR/lsp.out" 2>&1; then
    echo "[PASS] vlangc lsp"
    PASS=$((PASS + 1))
else
    echo "[FAIL] vlangc lsp"; cat "$OUT_DIR/lsp.out"
    FAIL=$((FAIL + 1))
fi

# VS Code 扩展：语法文件与扩展入口（需要 node，并在 editors/vscode 里 npm install 过）
if command -v node > /dev/null && [ -d editors/vscode/node_modules/vscode-textmate ]; then
    if (cd editors/vscode && node test/grammar.test.js && node test/extension.test.js) > "$OUT_DIR/vscode.out" 2>&1; then
        echo "[PASS] VS Code 扩展"
        PASS=$((PASS + 1))
    else
        echo "[FAIL] VS Code 扩展"; cat "$OUT_DIR/vscode.out"
        FAIL=$((FAIL + 1))
    fi
else
    echo "[SKIP] VS Code 扩展（需要 node 与 editors/vscode 的 npm install）"
fi

# 语言服务器（.vsl 着色器）：空诊断、文档符号、悬停、补全，以及不匹配括号/未闭合注释与字符串诊断
if python3 - ./vlangc "$OUT_DIR" > "$OUT_DIR/lsp_vsl.out" 2>&1 <<'PY'
import json
import os
import subprocess
import sys

vlangc, out_dir = sys.argv[1], os.path.abspath(sys.argv[2])
proc = subprocess.Popen([vlangc, "lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
next_id = 0
failures = []


def send(obj):
    body = json.dumps(obj).encode()
    proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
    proc.stdin.flush()


def read():
    length = 0
    while True:
        line = proc.stdout.readline()
        if not line:
            raise SystemExit("server closed the connection")
        line = line.strip()
        if not line:
            break
        if line.lower().startswith(b"content-length:"):
            length = int(line.split(b":")[1])
    return json.loads(proc.stdout.read(length))


def request(method, params):
    global next_id
    next_id += 1
    send({"jsonrpc": "2.0", "id": next_id, "method": method, "params": params})
    while True:
        msg = read()
        if msg.get("id") == next_id:
            return msg.get("result")


def notification(method):
    while True:
        msg = read()
        if msg.get("method") == method:
            return msg["params"]


def check(name, ok, detail=""):
    if not ok:
        failures.append(f"{name}: {detail}")


valid_text = """// Vitra Shader Language sample with {([ in comment
/* block comment with { and " */
uniform u_mvp: mat4;
texture u_albedo: sampler2D;
in a_pos: vec3;
varying v_uv: vec2;
const EPS: f32 = 1.5e-3;

func shade(n: vec3, l: vec3) -> f32 {
    return max(dot(normalize(n), normalize(l)), 0.0);
}

@vertex
func vs_main() -> vec4 {
    let idx = vertex_index;
    let tag = "brace { inside string";
    return u_mvp * vec4(a_pos, 1.0);
}

@fragment
func fs_main() -> vec4 {
    let base = sample(u_albedo, v_uv);
    let edge = smoothstep(0.0, 1.0, frag_coord.x);
    if !front_facing { discard; }
    return vec4(base.rgb * shade(vec3(0.0, 1.0, 0.0), vec3(0.0, 1.0, 0.0)) * edge, base.a);
}

@compute
func cs_main() {
    let x: f32 = 1.0;
}
"""

valid_path = os.path.join(out_dir, "shader.vsl")
with open(valid_path, "w", encoding="utf-8") as f:
    f.write(valid_text)
valid_uri = "file://" + valid_path
lines = valid_text.split("\n")


def pos(needle, line_contains, offset=0):
    for i, line in enumerate(lines):
        if line_contains in line:
            return {"line": i, "character": line.index(needle) + offset}
    raise SystemExit("not found: " + line_contains)


init = request("initialize", {"capabilities": {}, "processId": None, "rootUri": None})
check("initialize", init and init["capabilities"]["hoverProvider"] is True, init)
send({"jsonrpc": "2.0", "method": "initialized", "params": {}})

send({"jsonrpc": "2.0", "method": "textDocument/didOpen",
      "params": {"textDocument": {"uri": valid_uri, "languageId": "vsl", "version": 1, "text": valid_text}}})
diag_params = notification("textDocument/publishDiagnostics")
check("valid uri", diag_params["uri"] == valid_uri, diag_params)
check("valid empty diagnostics", diag_params["diagnostics"] == [], diag_params)

doc = {"uri": valid_uri}
symbols = request("textDocument/documentSymbol", {"textDocument": doc})
sym_names = {s["name"]: s for s in symbols or []}
expected_syms = {"u_mvp", "u_albedo", "a_pos", "v_uv", "EPS", "shade", "vs_main", "fs_main", "cs_main"}
check("documentSymbol names", expected_syms <= set(sym_names), sym_names.keys())
check("vertex detail", "vs_main" in sym_names and "@vertex" in sym_names["vs_main"]["detail"], sym_names.get("vs_main"))
check("fragment detail", "fs_main" in sym_names and "@fragment" in sym_names["fs_main"]["detail"], sym_names.get("fs_main"))
check("compute detail", "cs_main" in sym_names and "@compute" in sym_names["cs_main"]["detail"], sym_names.get("cs_main"))

hover_type = request("textDocument/hover", {"textDocument": doc, "position": pos("mat4", "uniform u_mvp", 1)})
check("hover type", hover_type and "mat4" in hover_type["contents"]["value"], hover_type)
hover_kw = request("textDocument/hover", {"textDocument": doc, "position": pos("discard", "discard;", 1)})
check("hover keyword", hover_kw and "discard" in hover_kw["contents"]["value"], hover_kw)
hover_attr = request("textDocument/hover", {"textDocument": doc, "position": pos("@vertex", "@vertex", 2)})
check("hover attribute", hover_attr and "@vertex" in hover_attr["contents"]["value"], hover_attr)
hover_bvar = request("textDocument/hover", {"textDocument": doc, "position": pos("frag_coord", "frag_coord.x", 2)})
check("hover builtin var", hover_bvar and "frag_coord" in hover_bvar["contents"]["value"], hover_bvar)
hover_dot = request("textDocument/hover", {"textDocument": doc, "position": pos("dot", "dot(normalize", 1)})
check("hover builtin dot", hover_dot and "func dot" in hover_dot["contents"]["value"], hover_dot)
hover_sample = request("textDocument/hover", {"textDocument": doc, "position": pos("sample", "sample(u_albedo", 2)})
check("hover builtin sample", hover_sample and "func sample" in hover_sample["contents"]["value"], hover_sample)
hover_sym = request("textDocument/hover", {"textDocument": doc, "position": pos("u_mvp", "return u_mvp", 1)})
check("hover declared symbol", hover_sym and "uniform u_mvp: mat4" in hover_sym["contents"]["value"], hover_sym)

comp = request("textDocument/completion", {"textDocument": doc, "position": pos("let x", "let x: f32", 0)})
labels = {i["label"] for i in (comp or {}).get("items", [])}
needed_comp = {
    "vec4", "mat4", "sampler2D", "uniform", "varying", "discard",
    "@vertex", "@fragment", "@compute",
    "vertex_index", "frag_coord", "front_facing",
    "dot", "cross", "normalize", "smoothstep", "sample",
    "u_mvp", "u_albedo", "a_pos", "v_uv", "shade", "vs_main", "fs_main",
}
check("completion items", needed_comp <= labels, needed_comp - labels)

comp_swz = request("textDocument/completion", {"textDocument": doc, "position": pos("rgb", "base.rgb", 0)})
swz_labels = {i["label"] for i in (comp_swz or {}).get("items", [])}
check("swizzle completion", {"x", "xyz", "rgb", "rgba"} <= swz_labels, swz_labels)

# 不平衡花括号的非法 .vsl：应给出带行列号的错误诊断
bad_uri = "file://" + os.path.join(out_dir, "broken.vsl")
bad_text = "@fragment\nfunc broken() -> vec4 {\n    let c = vec4(1.0, 0.0, 0.0, 1.0);\n    return c;\n"
send({"jsonrpc": "2.0", "method": "textDocument/didOpen",
      "params": {"textDocument": {"uri": bad_uri, "languageId": "vsl", "version": 1, "text": bad_text}}})
bad_diag = notification("textDocument/publishDiagnostics")
check("broken uri", bad_diag["uri"] == bad_uri, bad_diag)
check("unbalanced brace diagnostic",
      len(bad_diag["diagnostics"]) == 1
      and bad_diag["diagnostics"][0]["severity"] == 1
      and bad_diag["diagnostics"][0]["range"]["start"]["line"] == 1
      and "{" in bad_diag["diagnostics"][0]["message"],
      bad_diag)

# 未闭合块注释与字符串诊断
bad2_text = 'func bad2() {\n    let s = "unclosed\n    /* never closed\n}\n'
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": bad_uri, "version": 2}, "contentChanges": [{"text": bad2_text}]}})
bad2_diag = notification("textDocument/publishDiagnostics")
msgs = [d["message"] for d in bad2_diag["diagnostics"]]
check("unclosed string/comment diagnostics",
      any("string" in m for m in msgs) and any("comment" in m for m in msgs),
      bad2_diag)

request("shutdown", None)
send({"jsonrpc": "2.0", "method": "exit"})
proc.wait(timeout=10)
check("exit status", proc.returncode == 0, proc.returncode)
if failures:
    print("\n".join(failures))
    sys.exit(1)
print("vsl lsp ok")
PY
then
    echo "[PASS] vlangc lsp (.vsl)"
    PASS=$((PASS + 1))
else
    echo "[FAIL] vlangc lsp (.vsl)"; cat "$OUT_DIR/lsp_vsl.out"
    FAIL=$((FAIL + 1))
fi

# 文档：参考文档和 README 中的每个例子都要能编译运行、输出一致，链接都要有效
if python3 tools/doctest.py --vlangc ./vlangc docs/reference/*.md README.md > "$OUT_DIR/doctest.out" 2>&1; then
    echo "[PASS] 文档例子 ($(tail -1 "$OUT_DIR/doctest.out"))"
    PASS=$((PASS + 1))
else
    echo "[FAIL] 文档例子"; cat "$OUT_DIR/doctest.out"
    FAIL=$((FAIL + 1))
fi

# bindgen：生成的顶层声明全部带 pub，可直接作为模块导入
bg_ok=1
BG_DIR="$OUT_DIR/bindgen"; mkdir -p "$BG_DIR"
cat > "$BG_DIR/demo.h" <<'EOF'
#define DEMO_MAX 42
typedef enum { DEMO_A = 0, DEMO_B = 1 } DemoKind;
typedef struct __attribute__((packed)) { unsigned char tag; unsigned int len; } DemoHdr;
typedef union { int i; float f; } DemoVal;
int demo_add(int a, int b);
EOF
./vlangc bindgen "$BG_DIR/demo.h" -o "$BG_DIR/demo.vl" || bg_ok=0
grep -q "^pub const DEMO_MAX: i64 = 42;" "$BG_DIR/demo.vl" || bg_ok=0
grep -q "^pub enum DemoKind : i32" "$BG_DIR/demo.vl" || bg_ok=0
grep -q "^pub @packed$" "$BG_DIR/demo.vl" || bg_ok=0
grep -q "^pub union DemoVal" "$BG_DIR/demo.vl" || bg_ok=0
grep -q '^pub extern "C" func demo_add(' "$BG_DIR/demo.vl" || bg_ok=0
cat > "$BG_DIR/use_demo.vl" <<'EOF'
import demo;
func main() {
    let h = demo.DemoHdr(tag: 1, len: 2);
    let v = demo.DemoVal(i: int(demo.DEMO_MAX));
    let k = demo.DemoKind.DEMO_B;
    println(h.tag, v.i, int(k));
}
EOF
./vlangc --check "$BG_DIR/use_demo.vl" > "$BG_DIR/check.out" 2>&1 || bg_ok=0
! grep -q "warning:" "$BG_DIR/check.out" || bg_ok=0
if [ $bg_ok -eq 1 ]; then
    echo "[PASS] vlangc bindgen pub"
    PASS=$((PASS + 1))
else
    echo "[FAIL] vlangc bindgen pub"; cat "$BG_DIR/demo.vl" "$BG_DIR/check.out" 2>/dev/null
    FAIL=$((FAIL + 1))
fi

# vlangc test 自动将 . 加入模块搜索路径（子目录测试可直接 import 根目录下的模块）
tpath_ok=1
TP_DIR="$OUT_DIR/tpath"; mkdir -p "$TP_DIR/pkg" "$TP_DIR/tests"
cat > "$TP_DIR/pkg/util.vl" <<'EOF'
pub func double(x: int) -> int { return x * 2; }
EOF
cat > "$TP_DIR/tests/util_test.vl" <<'EOF'
import testing;
import pkg.util;
func test_double() -> error { return testing.equal(util.double(21), 42, "double"); }
EOF
(cd "$TP_DIR" && "$OLDPWD/vlangc" test tests) > "$TP_DIR/out.txt" 2>&1 || tpath_ok=0
grep -q "^ok   tests/util_test.vl test_double" "$TP_DIR/out.txt" || tpath_ok=0
if [ $tpath_ok -eq 1 ]; then
    echo "[PASS] vlangc test 自动 -I ."
    PASS=$((PASS + 1))
else
    echo "[FAIL] vlangc test 自动 -I ."; cat "$TP_DIR/out.txt"
    FAIL=$((FAIL + 1))
fi

# L10 常量移位越界/负数警告 + New-4 for-in 字面量不分配堆 vector
warn_ok=1
cat > "$OUT_DIR/shift_warn.vl" <<'EOF'
func main() {
    let a = 1 << 32;
    let b = 1 >> -1;
    let c: i64 = 1;
    let d = c << 64;
    let e = 1;
    e <<= 32;
    println(a, b, d, e);
}
EOF
./vlangc --check "$OUT_DIR/shift_warn.vl" > "$OUT_DIR/shift_warn.out" 2>&1 || warn_ok=0
[ "$(grep -c "超出类型位宽" "$OUT_DIR/shift_warn.out")" -eq 4 ] || warn_ok=0
cat > "$OUT_DIR/shift_ok.vl" <<'EOF'
func main() {
    let a: i64 = 1;
    let b: u8 = 1;
    let c = (a << 33) + (b << 24);
    println(c);
}
EOF
./vlangc --check -Werror "$OUT_DIR/shift_ok.vl" > "$OUT_DIR/shift_ok.out" 2>&1 || warn_ok=0
cat > "$OUT_DIR/forin_noalloc.vl" <<'EOF'
func main() -> int {
    let s = 0;
    for d in [1, -1, 16, -16] { s += d; }
    return s;
}
EOF
./vlangc --no-alloc -emit-ir "$OUT_DIR/forin_noalloc.vl" -o "$OUT_DIR/forin_noalloc.ll" > "$OUT_DIR/forin_noalloc.out" 2>&1 || warn_ok=0
! grep -q "call .*@vlang_vector_" "$OUT_DIR/forin_noalloc.ll" || warn_ok=0
grep -q "\.forin\.lit" "$OUT_DIR/forin_noalloc.ll" || warn_ok=0
if [ $warn_ok -eq 1 ]; then
    echo "[PASS] 移位警告与 for-in 零堆分配"
    PASS=$((PASS + 1))
else
    echo "[FAIL] 移位警告与 for-in 零堆分配"
    cat "$OUT_DIR/shift_warn.out" "$OUT_DIR/shift_ok.out" "$OUT_DIR/forin_noalloc.out" 2>/dev/null
    FAIL=$((FAIL + 1))
fi

# protoc-gen-vlang 与 protoc 互通（没有 protoc 时跳过）
if command -v protoc > /dev/null; then
    if test/protoc/run.sh > "$OUT_DIR/protoc.out" 2>&1; then
        echo "[PASS] protoc-gen-vlang"
        PASS=$((PASS + 1))
    else
        echo "[FAIL] protoc-gen-vlang"
        cat "$OUT_DIR/protoc.out"
        FAIL=$((FAIL + 1))
    fi
else
    echo "[SKIP] protoc-gen-vlang：没有 protoc"
fi

echo "结果: $PASS 通过, $FAIL 失败 (共 $((PASS + FAIL)) 个)"
[ "$FAIL" -eq 0 ]
