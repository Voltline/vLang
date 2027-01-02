#!/usr/bin/env python3
"""Drive `vlangc lsp` over stdio and check diagnostics, hover, definition, symbols and completion.

Usage: client.py VLANGC SAMPLE   (exit status 0 when every check passes)
"""
import json
import os
import subprocess
import sys

vlangc, sample = sys.argv[1], os.path.abspath(sys.argv[2])
# 样例导入 modules.vis.a.shapes：从 test/ 目录查找
proc = subprocess.Popen([vlangc, "lsp", "-I", os.path.dirname(os.path.dirname(sample))],
                        stdin=subprocess.PIPE, stdout=subprocess.PIPE)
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


uri = "file://" + sample
text = open(sample, encoding="utf-8").read()
lines = text.split("\n")


def pos(needle, line_contains, offset=0):
    for i, line in enumerate(lines):
        if line_contains in line:
            return {"line": i, "character": line.index(needle) + offset}
    raise SystemExit("not found: " + line_contains)


init = request("initialize", {"capabilities": {}, "processId": None, "rootUri": None})
check("initialize", init["capabilities"]["hoverProvider"] is True, init)
check("signature help capability", "signatureHelpProvider" in init["capabilities"], init)
send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
send({"jsonrpc": "2.0", "method": "textDocument/didOpen",
      "params": {"textDocument": {"uri": uri, "languageId": "vlang", "version": 1, "text": text}}})
diags = notification("textDocument/publishDiagnostics")["diagnostics"]
check("one diagnostic", len(diags) == 1, diags)
if diags:
    d = diags[0]
    check("diagnostic line", d["range"]["start"]["line"] == pos("wrong", "let wrong")["line"], d)
    check("diagnostic severity", d["severity"] == 1, d)

doc = {"uri": uri}
hover = request("textDocument/hover", {"textDocument": doc, "position": pos("c.bump", "c.bump", 0)})
check("hover variable", hover and "let c: Counter" in hover["contents"]["value"], hover)
hover = request("textDocument/hover", {"textDocument": doc, "position": pos("twice", "let n = twice", 1)})
check("hover function", hover and "func twice(x: int) -> int" in hover["contents"]["value"], hover)
hover = request("textDocument/hover", {"textDocument": doc, "position": pos("bump", "c.bump", 0)})
check("hover method", hover and "Counter.bump(by: int) -> int" in hover["contents"]["value"], hover)
hover = request("textDocument/hover", {"textDocument": doc, "position": pos("make", "shapes.make", 0)})
check("hover module function", hover and "func make(x: int)" in hover["contents"]["value"], hover)
# "é" 之后的 n：UTF-16 列号
hover = request("textDocument/hover", {"textDocument": doc, "position": pos("n);", "println(p.x", 0)})
check("hover after non-ASCII", hover and "let n: int" in hover["contents"]["value"], hover)

defn = request("textDocument/definition", {"textDocument": doc, "position": pos("twice", "let n = twice", 0)})
check("definition local", defn and defn["uri"] == uri and defn["range"]["start"]["line"] == pos("func twice", "func twice")["line"], defn)
defn = request("textDocument/definition", {"textDocument": doc, "position": pos("make", "shapes.make", 0)})
check("definition in module", defn and defn["uri"].endswith("modules/vis/a/shapes.vl"), defn)

symbols = request("textDocument/documentSymbol", {"textDocument": doc})
names = {s["name"]: s for s in symbols or []}
check("symbols", {"Counter", "twice", "main"} <= set(names), names.keys())
if "Counter" in names:
    check("class children", {"count", "bump"} <= {c["name"] for c in names["Counter"]["children"]}, names["Counter"])

# 补全：在 "c." 之后，以及模块名 "shapes." 之后
edited = text.replace('let wrong: int = "text";', "println(c.);")
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": uri, "version": 2}, "contentChanges": [{"text": edited}]}})
lines = edited.split("\n")
comp = request("textDocument/completion", {"textDocument": doc, "position": pos("c.)", "println(c.)", 2)})
labels = {i["label"] for i in (comp or {}).get("items", [])}
check("member completion", {"count", "bump"} <= labels, labels)
edited2 = edited.replace("println(c.)", "println(shapes.)")
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": uri, "version": 3}, "contentChanges": [{"text": edited2}]}})
lines = edited2.split("\n")
comp = request("textDocument/completion", {"textDocument": doc, "position": pos("shapes.)", "println(shapes.)", 7)})
labels = {i["label"] for i in (comp or {}).get("items", [])}
check("module completion", {"make", "Point"} <= labels, labels)

# 没写完的代码：缺分号、括号和代码块都没闭合时也能补全
version = 10


def complete_at(source, marker, extra=0):
    """把 source 交给服务器，在 marker 出现处（再往后 extra 个字符）请求补全，返回 {label: item}"""
    global version, lines
    version += 1
    send({"jsonrpc": "2.0", "method": "textDocument/didChange",
          "params": {"textDocument": {"uri": uri, "version": version}, "contentChanges": [{"text": source}]}})
    lines = source.split("\n")
    for i, line in enumerate(lines):
        if marker in line:
            at = {"line": i, "character": line.index(marker) + len(marker) + extra}
            break
    else:
        raise SystemExit("not found: " + marker)
    comp = request("textDocument/completion", {"textDocument": doc, "position": at})
    return {i["label"]: i for i in (comp or {}).get("items", [])}, at


head = text.split("func main()")[0].replace("import modules.vis.a.shapes;", "import modules.vis.a.shapes;\nimport std;\nimport net;\nimport os;")
unfinished = head + "func main() {\n    let c = new Counter();\n    net."
items, _ = complete_at(unfinished, "    net.")
check("module members, unclosed body", {"tcp_listen", "tcp_accept"} <= set(items), sorted(items))
check("module member signature", items.get("tcp_listen", {}).get("detail", "") == "func tcp_listen(port: int) -> int", items.get("tcp_listen"))
check("builtin parameter names", items.get("udp_sendto", {}).get("detail") == "func udp_sendto(fd: int, host: string, port: int, data: string) -> int", items.get("udp_sendto"))
items, _ = complete_at(head + "func main() {\n    let c = new Counter();\n    println(c.\n    let x = 1;\n}\n", "println(c.")
check("member, unclosed call", {"count", "bump"} <= set(items), sorted(items))
check("method signature", items.get("bump", {}).get("detail") == "func Counter.bump(by: int) -> int", items.get("bump"))
items, _ = complete_at(head + "func main() {\n    let counter = new Counter();\n    let total = 3\n    std.sl\n}\n", "std.sl")
check("std members, missing semicolon above", "sleep_ms" in items and "parallel_for" in items, sorted(items))
items, _ = complete_at(head + "func main() {\n    std.\n}\n", "    std.")
check("std parameter names", items.get("format_time", {}).get("detail") == "func format_time(when: i64, fmt: string) -> string"
      and items.get("parallel_for", {}).get("detail", "").startswith("func parallel_for(lo: int, hi: int, grain: int, body: "),
      (items.get("format_time"), items.get("parallel_for")))
items, _ = complete_at(head + "func main() {\n    os.\n}\n", "    os.")
check("os parameter names", items.get("set_env", {}).get("detail") == "func set_env(name: string, value: string) -> error", items.get("set_env"))
items, _ = complete_at(head + "func main() {\n    let counter = new Counter();\n    if (counter.count > 0) {\n        cou", "        cou")
check("locals in scope", {"counter", "twice", "Counter", "let"} <= set(items), sorted(items))
check("local detail", items.get("counter", {}).get("detail") == "let counter: Counter", items.get("counter"))
check("function doc comment", "twice" in items, items.get("twice"))
items, _ = complete_at(head + "func main() {\n    let p = shapes.make(1);\n    p.\n}\n", "    p.")
check("module class members", "x" in items, sorted(items))
# 签名提示：第几个参数
version += 1
sig_src = head + "func main() {\n    let c = new Counter();\n    println(twice(c.bump(2, \n"
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": uri, "version": version}, "contentChanges": [{"text": sig_src}]}})
sl = sig_src.split("\n")
at = {"line": len(sl) - 2, "character": len(sl[-2])}
sig = request("textDocument/signatureHelp", {"textDocument": doc, "position": at})
check("signature help", sig and sig["signatures"][0]["label"] == "func Counter.bump(by: int) -> int" and sig["activeParameter"] == 1, sig)
version += 1
sig_src = head + "func main() {\n    net.tcp_listen(\n"
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": uri, "version": version}, "contentChanges": [{"text": sig_src}]}})
sl = sig_src.split("\n")
sig = request("textDocument/signatureHelp", {"textDocument": doc, "position": {"line": len(sl) - 2, "character": len(sl[-2])}})
check("module signature help", sig and sig["signatures"][0]["label"] == "func tcp_listen(port: int) -> int"
      and sig["signatures"][0]["parameters"] == [{"label": "port: int"}] and sig["activeParameter"] == 0, sig)

# 语法错误的文件：服务器照常报告诊断，不会退出
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": uri, "version": 4}, "contentChanges": [{"text": "func main( {\n  let = ;\n"}]}})
diags = notification("textDocument/publishDiagnostics")["diagnostics"]
check("syntax error diagnostics", len(diags) >= 1 and all(d["severity"] == 1 for d in diags), diags)
check("still answering", request("textDocument/documentSymbol", {"textDocument": doc}) is not None)

request("shutdown", None)
send({"jsonrpc": "2.0", "method": "exit"})
proc.wait(timeout=10)
check("exit status", proc.returncode == 0, proc.returncode)
if failures:
    print("\n".join(failures))
    sys.exit(1)
print("lsp ok")
