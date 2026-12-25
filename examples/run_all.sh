#!/bin/bash
# Build every example and compare its output with the recorded .expected file.
#   bash run_all.sh            (binaries go to $OUT, default a temp dir)
# Needs vlangc on PATH (or VLANGC=/path/to/vlangc) and clang for 07-c-interop.
cd "$(dirname "$0")" || exit 1
VLANGC="${VLANGC:-vlangc}"
OUT="${OUT:-$(mktemp -d)}"
pass=0; fail=0

check() {   # name, command..., compares stdout with $EXPECTED
    local name="$1"; shift
    if diff <("$@" 2>/dev/null) "$EXPECTED" >/dev/null; then
        echo "[PASS] $name"; pass=$((pass + 1))
    else
        echo "[FAIL] $name"; fail=$((fail + 1))
    fi
}

build() {   # dir, extra args...
    local dir="$1"; shift
    "$VLANGC" -O2 "$dir/main.vl" -o "$OUT/${dir%%-*}" "$@" || { echo "[FAIL] $dir (build)"; fail=$((fail + 1)); return 1; }
}

build 00-hello && "$OUT/00" >/dev/null && { echo "[PASS] 00-hello"; pass=$((pass + 1)); }
build 01-calc && EXPECTED=01-calc/demo.expected check 01-calc "$OUT/01" < 01-calc/demo.input
build 02-life && EXPECTED=02-life/demo.expected check 02-life "$OUT/02"
build 03-mandelbrot && EXPECTED=03-mandelbrot/demo.expected check 03-mandelbrot "$OUT/03"
build 04-generics && EXPECTED=04-generics/demo.expected check 04-generics "$OUT/04"
build 05-adventure && EXPECTED=05-adventure/walkthrough.expected check 05-adventure "$OUT/05" < 05-adventure/walkthrough.input
build 06-pipeline && EXPECTED=06-pipeline/demo.expected check 06-pipeline "$OUT/06"
clang -O2 -c 07-c-interop/geom.c -o "$OUT/geom.o" && build 07-c-interop "$OUT/geom.o" -lm &&
    EXPECTED=07-c-interop/demo.expected check 07-c-interop "$OUT/07"
build 08-brainfuck && EXPECTED=08-brainfuck/hello.expected check 08-brainfuck/hello "$OUT/08" 08-brainfuck/hello.bf &&
    EXPECTED=08-brainfuck/rot13.expected check 08-brainfuck/rot13 "$OUT/08" 08-brainfuck/rot13.bf < 08-brainfuck/rot13.input
build 09-json && EXPECTED=09-json/data.expected check 09-json "$OUT/09" 09-json/data.json &&
    EXPECTED=09-json/query.expected check 09-json/query "$OUT/09" 09-json/data.json 'servers[1].name'
build 10-maze && EXPECTED=10-maze/demo.expected check 10-maze "$OUT/10"
build 11-sudoku && EXPECTED=11-sudoku/demo.expected check 11-sudoku "$OUT/11" 11-sudoku/puzzles.txt
rm -f "$OUT/inventory.csv"
build 12-modules-and-tests && (cd "$OUT" && diff <(./12 inventory.csv < "$OLDPWD/12-modules-and-tests/commands.input") \
    "$OLDPWD/12-modules-and-tests/commands.expected" >/dev/null) &&
    { echo "[PASS] 12-modules-and-tests"; pass=$((pass + 1)); } || { echo "[FAIL] 12-modules-and-tests"; fail=$((fail + 1)); }
if (cd 12-modules-and-tests && "$VLANGC" test inv -I . >/dev/null 2>&1); then
    echo "[PASS] 12-modules-and-tests (vlangc test)"; pass=$((pass + 1))
else echo "[FAIL] 12-modules-and-tests (vlangc test)"; fail=$((fail + 1)); fi
build 13-fft && EXPECTED=13-fft/demo.expected check 13-fft "$OUT/13"
build 14-wordfreq && EXPECTED=14-wordfreq/sample.expected check 14-wordfreq "$OUT/14" -n 5 14-wordfreq/sample.txt
build 15-minishell && (cd /tmp && diff <("$OUT/15" < "$OLDPWD/15-minishell/script.input" 2>&1) "$OLDPWD/15-minishell/script.expected" >/dev/null) &&
    { echo "[PASS] 15-minishell"; pass=$((pass + 1)); } || { echo "[FAIL] 15-minishell"; fail=$((fail + 1)); }
build 16-bank && EXPECTED=16-bank/demo.expected check 16-bank "$OUT/16"
build 17-huffman && EXPECTED=17-huffman/sample.expected check 17-huffman "$OUT/17" 17-huffman/sample.txt
build 18-lisp && EXPECTED=18-lisp/demo.expected check 18-lisp bash -c "'$OUT/18' 18-lisp/demo.lisp 2>&1"
build 19-http-server && EXPECTED=19-http-server/demo.expected check 19-http-server timeout 20 "$OUT/19"
build 20-raytracer && "$OUT/20" "$OUT/scene.bmp" >/dev/null 2>&1 && "$OUT/20" "$OUT/scene1.bmp" 1 >/dev/null 2>&1 &&
    cmp -s "$OUT/scene.bmp" "$OUT/scene1.bmp" && { echo "[PASS] 20-raytracer (parallel == serial)"; pass=$((pass + 1)); }

build 21-bigint && EXPECTED=21-bigint/demo.expected check 21-bigint "$OUT/21"
build 22-regex && EXPECTED=22-regex/demo.expected check 22-regex bash -c "cd 22-regex && '$OUT/22' -n '\\d+' fruit.txt; '$OUT/22' '^(apple|date)\$' fruit.txt; '$OUT/22' -c '[aeiou]r' fruit.txt; '$OUT/22' -c \"\$(cat pathological.pattern)\" aaa.txt"
build 23-minisql && EXPECTED=23-minisql/demo.expected check 23-minisql "$OUT/23" < 23-minisql/demo.sql
build 24-bytecode-vm && EXPECTED=24-bytecode-vm/demo.expected check 24-bytecode-vm "$OUT/24" 24-bytecode-vm/demo.tiny &&
    EXPECTED=24-bytecode-vm/demo.dis check 24-bytecode-vm/dis "$OUT/24" 24-bytecode-vm/demo.tiny --dis
build 25-chess-perft && EXPECTED=25-chess-perft/demo.expected check 25-chess-perft "$OUT/25" 4
build 26-graphs && EXPECTED=26-graphs/demo.expected check 26-graphs "$OUT/26" 26-graphs/roads.txt
build 27-event-loop && EXPECTED=27-event-loop/demo.expected check 27-event-loop "$OUT/27"
build 28-kvstore && EXPECTED=28-kvstore/demo.expected check 28-kvstore "$OUT/28" demo
build 29-connect-four && EXPECTED=29-connect-four/demo.expected check 29-connect-four "$OUT/29"
VLANG_DIR="${VLANG_DIR:-$(dirname "$(readlink -f "$(command -v "$VLANGC")")")}"
EXPECTED=30-freestanding/demo.expected check 30-freestanding env VLANG_DIR="$VLANG_DIR" OUT="$OUT/30" sh 30-freestanding/build.sh
build 31-markdown && EXPECTED=31-markdown/sample.expected check 31-markdown "$OUT/31" 31-markdown/sample.md
build 32-reflection && EXPECTED=32-reflection/commands.expected check 32-reflection "$OUT/32" < 32-reflection/commands.input
build 33-utf8 && EXPECTED=33-utf8/demo.expected check 33-utf8 "$OUT/33"
build 34-image-filters && EXPECTED=34-image-filters/demo.expected check 34-image-filters "$OUT/34"
build 35-actors && EXPECTED=35-actors/demo.expected check 35-actors "$OUT/35"

echo "passed: $pass, failed: $fail"
[ "$fail" -eq 0 ]
