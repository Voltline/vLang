#!/bin/sh
# Build the freestanding module, link it into the C host with the minimal
# runtime (libvlangrt-core.a: refcount and panic support, no libc calls
# beyond memset/memmove), and run it.
#   VLANG_DIR=/path/to/vLang sh build.sh
set -e
cd "$(dirname "$0")"
OUT="${OUT:-build}"
VLANG_DIR="${VLANG_DIR:-$(dirname "$(readlink -f "$(command -v vlangc)")")}"
mkdir -p "$OUT"
vlangc --freestanding --no-alloc -c console.vl -o "$OUT/console.o"
clang -O2 host.c "$OUT/console.o" "$VLANG_DIR/libvlangrt-core.a" -o "$OUT/host"
"$OUT/host"
