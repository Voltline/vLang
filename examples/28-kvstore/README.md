# 28-kvstore: a durable key-value store

Every change is appended to a log as a record with a CRC-32 checksum; opening the store replays the log. The demo then:

1. writes 53 records;
2. simulates a crash in the middle of an append (half a record) and shows that reopening drops the torn tail;
3. compacts the log through a temporary file and an atomic `os.rename`;
4. flips one bit in a record and shows that replay stops at the damaged record.

```bash
vlangc run main.vl -- demo
vlangc run main.vl -- my.db set lang vLang   # also: get K, del K, list, compact
```

Shows: binary record layout with `span.write_u32`/`read_u32` and `copy_from`, a table-driven CRC in a `[256]u32`, `os.open("a")`, `File.write_bytes`, `os.rename`.
