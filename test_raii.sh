#!/bin/bash
# RAII 内存泄漏测试脚本
# Linux 用 valgrind、macOS 用 leaks 检测每个 RAII 测试用例

set -e

COMPILER="./vlangc"

# 优先使用 clang-18，否则使用 PATH 中的 clang
CLANG="$(command -v clang-18 || command -v clang || true)"
if [ -z "$CLANG" ]; then
    echo "未找到 clang" >&2
    exit 1
fi

if command -v valgrind >/dev/null 2>&1; then
    CHECKER=valgrind
elif command -v leaks >/dev/null 2>&1; then
    CHECKER=leaks
else
    echo "未找到 valgrind 或 leaks，无法检测内存泄漏" >&2
    exit 1
fi

TESTS=(
    "test/test_raii_string.vl"
    "test/test_raii_class.vl"
    "test/test_raii_func.vl"
    "test/test_raii_linked_list.vl"
    "test/test17.vl"
    "test/test18.vl"
    "test/test20.vl"
    "test/test_string.vl"
    "test/test_vector_class.vl"
    "test/test_format.vl"
    "test/test_list.vl"
    "test/test_string_ops.vl"
    "test/test_os.vl"
)

PASS=0
FAIL=0

for src in "${TESTS[@]}"; do
    name=$(basename "$src" .vl)
    ll="/tmp/${name}.ll"
    bin="/tmp/${name}_bin"

    echo "========================================"
    echo "== $src =="

    # 编译到 LLVM IR
    if ! $COMPILER "$src" -emit-ir -o "$ll" 2>&1; then
        echo "  [SKIP] 编译失败"
        FAIL=$((FAIL + 1))
        continue
    fi

    # 编译到可执行文件
    if ! "$CLANG" -Wno-override-module "$ll" -o "$bin" -L. -lvlangrt -lm -lpthread 2>&1; then
        echo "  [SKIP] clang 链接失败"
        FAIL=$((FAIL + 1))
        continue
    fi

    # macOS：leaks 退出码 0 表示无泄漏，1 表示有泄漏，其他为检测失败
    if [ "$CHECKER" = leaks ]; then
        LEAKS_EXIT=0
        leaks --atExit -- "$bin" </dev/null || LEAKS_EXIT=$?
        if [ "$LEAKS_EXIT" -eq 0 ]; then
            echo "  [PASS] 无内存泄漏"
            PASS=$((PASS + 1))
        elif [ "$LEAKS_EXIT" -eq 1 ]; then
            echo "  [LEAK] 存在内存泄漏!"
            FAIL=$((FAIL + 1))
        else
            echo "  [FAIL] leaks 检测失败 (exit=$LEAKS_EXIT)"
            FAIL=$((FAIL + 1))
        fi
        echo ""
        continue
    fi

    # 用 valgrind 运行
    echo "--- 程序输出 ---"
    VG_OUTPUT=$(valgrind --leak-check=full --show-leak-kinds=all --error-exitcode=99 "$bin" 2>&1) || true

    # 提取程序输出（非 valgrind 行）
    echo "$VG_OUTPUT" | grep -v "^==" || true

    # 提取 valgrind 摘要
    echo "--- valgrind 摘要 ---"
    echo "$VG_OUTPUT" | grep -E "(definitely|indirectly|possibly|still reachable|LEAK SUMMARY|ERROR SUMMARY|total heap)" || true

    if echo "$VG_OUTPUT" | grep -q "All heap blocks were freed"; then
        echo "  [PASS] 无内存泄漏"
        PASS=$((PASS + 1))
    elif echo "$VG_OUTPUT" | grep -q "definitely lost: 0 bytes"; then
        if echo "$VG_OUTPUT" | grep -q "indirectly lost: 0 bytes"; then
            echo "  [PASS] 无确定性泄漏"
            PASS=$((PASS + 1))
        else
            echo "  [LEAK] 存在间接泄漏"
            FAIL=$((FAIL + 1))
        fi
    else
        echo "  [LEAK] 存在确定性泄漏!"
        FAIL=$((FAIL + 1))
    fi
    echo ""
done

echo "========================================"
echo "结果: $PASS 通过, $FAIL 失败 (共 ${#TESTS[@]} 个)"
[ "$FAIL" -eq 0 ]
