#!/bin/bash
# protoc-gen-vlang: generates test/protoc/proto/*.proto, then checks both directions against protoc
set -euo pipefail
cd "$(dirname "$0")"
VLANGC=../../vlangc
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
"$VLANGC" ../../tools/protoc-gen-vlang/main.vl -o "$OUT/protoc-gen-vlang" 2>/dev/null
mkdir -p "$OUT/gen"
protoc --plugin=protoc-gen-vlang="$OUT/protoc-gen-vlang" -Iproto --vlang_out="$OUT/gen" all.proto sub/kinds.proto
cp rt.vl "$OUT/gen/"
"$VLANGC" "$OUT/gen/rt.vl" -o "$OUT/rt" 2>/dev/null
"$OUT/rt" encode "$OUT/v.bin"
protoc -Iproto --decode=test.All all.proto < "$OUT/v.bin" > "$OUT/decoded.txt"
diff decoded.expected "$OUT/decoded.txt"
sed 's/id: 42/name: "nm"/' decoded.expected | protoc -Iproto --encode=test.All all.proto > "$OUT/p.bin"
"$OUT/rt" decode "$OUT/p.bin" > "$OUT/rt.txt"
diff rt.expected "$OUT/rt.txt"
echo "[PASS] protoc-gen-vlang"
