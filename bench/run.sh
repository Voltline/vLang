#!/bin/bash
# 内存模型基准：每个程序以 -O2 编译，跑 5 次，报告最短用时和峰值内存
# 用法: bench/run.sh [vlangc 路径]
set -e
cd "$(dirname "$0")/.."
VLANGC="${1:-./vlangc}"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
printf "%-10s %8s %10s\n" bench ms peak_KB
for src in bench/*.vl; do
    b=$(basename "$src" .vl)
    "$VLANGC" "$src" -emit-ir -o "$OUT/$b.ll" 2>/dev/null
    clang -w -O2 "$OUT/$b.ll" libvlangrt.a -lpthread -lm -o "$OUT/$b"
    best=999999; peak=0
    for i in 1 2 3 4 5; do
        if [ "$(uname)" = Darwin ]; then
            stats=$( { /usr/bin/time -l "$OUT/$b" > /dev/null; } 2>&1 )
            ms=$(echo "$stats" | awk '/real/{printf "%d", $1*1000}')
            kb=$(echo "$stats" | awk '/maximum resident/{printf "%d", $1/1024}')
        else
            stats=$( { /usr/bin/time -f "%e %M" "$OUT/$b" > /dev/null; } 2>&1 )
            ms=$(echo "$stats" | awk '{printf "%d", $1*1000}')
            kb=$(echo "$stats" | awk '{print $2}')
        fi
        [ "$ms" -lt "$best" ] && best=$ms
        [ "$kb" -gt "$peak" ] && peak=$kb
    done
    printf "%-10s %8s %10s\n" "$b" "$best" "$peak"
done
