# 33-utf8: text that is more than ASCII

vLang strings are bytes. This example decodes UTF-8 into code points (rejecting overlong forms, surrogates and truncated sequences), measures terminal display width (CJK, Hangul and fullwidth forms take two columns, combining marks none), reverses text by code point, and wraps a paragraph that mixes English, Chinese and Japanese to a column width: CJK text may break between any two characters, closing punctuation stays on its line.

```bash
vlangc run main.vl -- 30
```

Shows: byte-level string work with `s[i]`, `string(span)` from a stack `[4]byte`, `\x` escapes for invalid input, f-string alignment computed from display width rather than bytes.
