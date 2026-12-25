# 22-regex: vgrep

A regular-expression engine built with Thompson's construction and run as a set of NFA states, so matching takes time linear in the input with no backtracking: the pattern in `pathological.pattern` (`a?` 30 times then `a` 30 times), which takes exponential time in a backtracking engine, matches instantly. Supports literals, `.`, `[abc]`, `[a-z]`, `[^...]`, `\d \w \s`, `* + ?`, `|`, groups, `^` and `$`.

```bash
vlangc -O2 main.vl -o vgrep
./vgrep -n '\d+' fruit.txt
./vgrep -c "$(cat pathological.pattern)" aaa.txt
```

The match counts were compared with `grep -E` on all the example sources for ten patterns; they agree.

Shows: a compiler from text into a `vector<State>` with back-patched exits, structs with `[256]bool` sets, value semantics (helpers that change a `State` return the new value).
