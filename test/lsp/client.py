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
