#!/usr/bin/env python3
"""Phase 2 migration: drop `*` from class types (`*Node` -> `Node`) in type positions.

Usage: migrate_pointers.py FILE...   (rewrites in place, prints changed files)
"""
import re
import sys

# `*T` after a type introducer: `: `, `-> `, `<`, `, ` inside generics/func types, or `(` of a func type
CLASS = r'(?=\*(?:[A-Z]|[a-z_]\w*\.[A-Z]))'  # *Name or *module.Name
PATTERN = re.compile(r'(?P<pre>(?::|->)\s*|<\s*|,\s*' + CLASS + r'|\(\s*' + CLASS + r'|func\(\s*)\*(?=[A-Za-z_])')

for path in sys.argv[1:]:
    text = open(path, encoding='utf-8').read()
    new = PATTERN.sub(lambda m: m.group('pre'), text)
    if new != text:
        open(path, 'w', encoding='utf-8').write(new)
        print(path)
