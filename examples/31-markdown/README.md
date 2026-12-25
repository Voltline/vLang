# 31-markdown: md2html

Converts a Markdown subset to HTML: headings, paragraphs, block quotes (converted recursively), bullet and numbered lists, fenced code with a language class, horizontal rules, and inline bold, italic, code and links. HTML special characters are escaped everywhere, including in link URLs.

```bash
vlangc run main.vl -- sample.md > sample.html
```

Shows: line-oriented parsing with a small writer class that tracks open blocks, recursion for quotes and nested inline markup, string building with `substr` and `find`.
