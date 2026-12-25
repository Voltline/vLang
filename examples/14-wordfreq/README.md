# 14-wordfreq: a command-line tool

Counts words in files, in directories (recursively, skipping hidden entries) or on stdin, and prints the top N with a bar chart.

```bash
vlangc run main.vl -- -n 10 -min 4 -ext .vl ..
cat sample.txt | vlangc run main.vl -- -n 5
```

Shows: flag parsing into an options `struct`, `os.stat`, `os.list_dir`, `os.read_file`, `os.stdin().read_all()`, merge sort on `vector<Count>`, f-string alignment (`{x:<14}`, `{n:>6}`).
