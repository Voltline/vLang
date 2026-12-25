# 23-minisql: an in-memory SQL subset

`CREATE TABLE`, `INSERT` (several rows at once), `SELECT` with `*`, columns, `COUNT/SUM/AVG/MIN/MAX`, `WHERE` with `AND`/`OR`/parentheses, `GROUP BY`, `ORDER BY ... [DESC]`, `LIMIT`, plus `UPDATE ... SET` and `DELETE`. Values are an enum `Cell { Null, Int(v), Text(s) }`; errors are reported per statement and the script continues.

```bash
vlangc -O2 main.vl -o minisql && ./minisql < demo.sql
```

Shows: payload enums compared with nested `match`, a `WHERE` tree of classes behind `interface Cond`, rows as `vector<vector<Cell>>` (rows are references, so `UPDATE` edits them through the loop variable), aligned table output.
