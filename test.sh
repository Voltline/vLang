#!/bin/bash
# 编译 test/ 下所有用例到 LLVM IR。
# error_* 用例应当报错（退出码 1），其余应当编译成功（退出码 0）。

cd "$(dirname "$0")" || exit 1

COMPILER="./vlangc"
if [ ! -x "$COMPILER" ]; then
    echo "未找到 $COMPILER，请先运行 make vlangc" >&2
    exit 1
fi

OUT_DIR="$(mktemp -d)"
trap 'rm -rf "$OUT_DIR"' EXIT

PASS=0
FAIL=0

for f in test/*.l25; do
    name=$(basename "$f" .l25)
    expected=0
    [[ "$name" == error_* ]] && expected=1

    log=$("$COMPILER" "$f" -emit-ir -o "$OUT_DIR/$name.ll" 2>&1)
    actual=$?

    if [ "$actual" -eq "$expected" ]; then
        echo "[PASS] $f"
        PASS=$((PASS + 1))
    else
        echo "[FAIL] $f (exit=$actual, 预期 $expected)"
        echo "$log"
        FAIL=$((FAIL + 1))
    fi
done

echo "结果: $PASS 通过, $FAIL 失败 (共 $((PASS + FAIL)) 个)"
[ "$FAIL" -eq 0 ]
