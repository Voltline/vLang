#!/usr/bin/env python3
"""Add `pub` to the top-level declarations of vLang modules.

Before `pub` existed every top-level declaration of an imported file was
visible to its importers. This tool keeps that meaning: it writes `pub` in
front of each top-level func, class, struct, union, enum, interface, const
and extern declaration, except names that start with `__` (helpers) and
files that contain `func main` (programs, which nobody imports).

Usage: migrate_pub.py [--dry-run] FILE...
Prints each changed file with the number of declarations made pub. Afterwards
remove `pub` again from what should stay internal to the module.
"""
import re
import sys

# A declaration at the start of a line (not indented), possibly after attributes such as @packed
DECL = re.compile(r'^(?P<attrs>(?:@[a-z_]+(?:\([^)]*\))?\s+)*)'
                  r'(?P<kw>func|class|struct|union|enum|interface|const|extern)\b'
                  r'(?P<rest>\s+(?:"C"\s+func\s+)?(?P<name>[A-Za-z_]\w*))')


def migrate(text: str) -> tuple[str, int]:
    if re.search(r'^\s*func\s+main\s*\(', text, re.M):
        return text, 0
    count = 0
    lines = text.split('\n')
    for i, line in enumerate(lines):
        match = DECL.match(line)
        if not match or match['name'].startswith('__'):
            continue
        lines[i] = match['attrs'] + 'pub ' + line[len(match['attrs']):]
        count += 1
    return '\n'.join(lines), count


def main() -> int:
    args = sys.argv[1:]
    dry = '--dry-run' in args
    files = [a for a in args if a != '--dry-run']
    if not files:
        print(__doc__)
        return 2
    for path in files:
        with open(path, encoding='utf-8') as f:
            text = f.read()
        new, count = migrate(text)
        if count:
            print(f'{path}: {count}')
            if not dry:
                with open(path, 'w', encoding='utf-8') as f:
                    f.write(new)
    return 0


if __name__ == '__main__':
    sys.exit(main())
