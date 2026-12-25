# 17-huffman: compression

Builds a Huffman tree from byte frequencies, prints the codes of the most common bytes, packs the bits into a `vector<byte>`, writes a small container (`HUF1`, length, 256 frequencies, bits), reads it back and decodes it.

```bash
vlangc run main.vl -- sample.txt
vlangc run main.vl -- ../09-json/main.vl /tmp/out.huf
```

Shows: `span<byte>` `write_u32`/`read_u64` for little-endian headers, `File.write_bytes`, `vector<byte>(span)`, `string(span)`, a class-based tree, `[256]Code` arrays passed and returned by value.
