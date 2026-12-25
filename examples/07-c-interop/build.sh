#!/bin/sh
# Build the C library, link it with the vLang program and run it.
#   sh build.sh            (outputs go to ./build)
set -e
cd "$(dirname "$0")"
OUT="${OUT:-build}"
mkdir -p "$OUT"
clang -O2 -c geom.c -o "$OUT/geom.o"
vlangc main.vl "$OUT/geom.o" -lm -o "$OUT/shapes"
"$OUT/shapes"
