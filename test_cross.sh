#!/bin/bash
# 在 QEMU 用户态里跑 RISC-V 64 和 AArch64 的用例：test/cross/ 下的全部用例，加上 test/ 里的几个 SIMD 和执行器用例。
# 每个用例在几种 CPU 上各跑一次（有和没有向量扩展、不同的向量宽度），输出都要和同名 .expected 一致。
# 需要：vlangc、llc、qemu-riscv64(-static)、qemu-aarch64(-static)，以及 riscv64/aarch64-linux-gnu-gcc 交叉编译器。
# 缺少某个架构的工具时跳过那个架构。

cd "$(dirname "$0")" || exit 1
COMPILER="./vlangc"
LLC="$(command -v llc || command -v llc-18 || true)"
# async 函数是 LLVM 协程，llc 不拆分它们：这样的 IR 先过 opt 的协程 pass
OPT="$(command -v opt || command -v opt-18 || true)"
if [ ! -x "$COMPILER" ] || [ -z "$LLC" ]; then
    echo "需要 ./vlangc 和 llc" >&2
    exit 1
fi

CASES=(test/cross/*.vl test/simd_basic.vl test/target_feature_guard.vl test/executor_basic.vl test/task_basic.vl test/default_executor.vl)
WORK="$(mktemp -d "${TMPDIR:-/tmp}/vlang_cross_XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
pass=0
fail=0

run_arch() {
    local arch="$1" triple="$2" qemu="$3"; shift 3
    local cc="$arch-linux-gnu-gcc"
    if ! command -v "$cc" >/dev/null || ! command -v "$qemu" >/dev/null; then
        echo "[SKIP] $arch：没有 $cc 或 $qemu"
        return
    fi
    local rt="$WORK/$arch"
    mkdir -p "$rt"
    for f in runtime/vlang_*.c; do
        [ "$(basename "$f")" = vlang_tls.c ] && continue
        "$cc" -O2 -std=c11 -w -Iruntime -D_GNU_SOURCE -pthread -c "$f" -o "$rt/$(basename "$f" .c).o" || return
    done
    ar rcs "$rt/libvlangrt.a" "$rt"/*.o
    local mattr=()
    [ "$arch" = riscv64 ] && mattr=(-mattr=+m,+a,+f,+d,+c)
    for src in "${CASES[@]}"; do
        local name bin expected
        name="$(basename "$src" .vl)"
        bin="$rt/$name"
        expected="${src%.vl}.expected"
        if ! "$COMPILER" "$src" --target "$triple" -emit-ir -o "$bin.ll" >"$bin.log" 2>&1 \
            || { grep -q presplitcoroutine "$bin.ll" \
                 && ! "$OPT" -passes='coro-early,cgscc(coro-split),coro-cleanup' "$bin.ll" -S -o "$bin.ll" >>"$bin.log" 2>&1; } \
            || ! "$LLC" -O2 -mtriple="$triple" "${mattr[@]}" -filetype=obj "$bin.ll" -o "$bin.o" >>"$bin.log" 2>&1 \
            || ! "$cc" -static "$bin.o" "$rt/libvlangrt.a" -lpthread -lm -o "$bin" >>"$bin.log" 2>&1; then
            echo "[FAIL] $arch $name：编译失败"
            sed -n 1,10p "$bin.log"
            fail=$((fail + 1))
            continue
        fi
        for cpu in "$@"; do
            if "$qemu" -cpu "$cpu" "$bin" 2>/dev/null | diff -q - "$expected" >/dev/null; then
                pass=$((pass + 1))
            else
                echo "[FAIL] $arch $name (-cpu $cpu)"
                "$qemu" -cpu "$cpu" "$bin" 2>&1 | diff - "$expected" | head -10
                fail=$((fail + 1))
            fi
        done
    done
}

pick() { command -v "$1-static" >/dev/null && echo "$1-static" || echo "$1"; }
run_arch riscv64 riscv64-unknown-linux-gnu "$(pick qemu-riscv64)" \
    rv64,v=false rv64,v=true,vlen=128 rv64,v=true,vlen=256 rv64,v=true,vlen=1024
run_arch aarch64 aarch64-unknown-linux-gnu "$(pick qemu-aarch64)" \
    cortex-a76 max,sve=off max,sve-default-vector-length=16 max,sve-default-vector-length=32 max

echo "结果: $pass 通过, $fail 失败"
[ "$fail" -eq 0 ]
