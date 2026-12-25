#!/usr/bin/env python3
"""Compile and run the vLang examples in Markdown documentation.

Usage: doctest.py [--vlangc PATH] [-v] FILE.md...

Every fenced block whose info string starts with `vlang` is an example:
- ```vlang          a complete program (has `func main`) is compiled and run; a block
                    without main is checked: top-level declarations get an empty main,
                    anything else is wrapped in `func main() { ... }`.
- ```vlang error    must fail to compile; the following ```text block, if any, holds a
                    substring of the error.
- ```vlang warning  must compile with a warning; the following ```text block, if any, holds a
                    substring of the warning.
- ```vlang ignore   is not checked (pseudo code, or depends on vOS or files).
- ```vlang module NAME.vl   is written next to the examples as an importable module.
A ```text block right after a program is its expected standard output.
Links to other Markdown files and their #anchors (GitHub heading ids) are checked too.
Exit status 1 when any example fails or any link is broken.
"""
import os
import re
import subprocess
import sys
import tempfile

TOP_LEVEL = re.compile(r'^\s*(pub\s+)?(func|class|struct|union|enum|interface|import|const|extern|export|@)')


def blocks(text):
    """Yield (line, info, code, following_text_block_or_None)."""
    lines = text.split('\n')
    i = 0
    found = []
    while i < len(lines):
        m = re.match(r'^```(\S*)\s*(.*)$', lines[i])
        if not m or not m.group(1):
            i += 1
            continue
        lang, rest = m.group(1), m.group(2).strip()
        start = i + 1
        j = start
        while j < len(lines) and not lines[j].startswith('```'):
            j += 1
        found.append((start, lang, rest, '\n'.join(lines[start:j])))
        i = j + 1
    for k, (line, lang, rest, code) in enumerate(found):
        if lang != 'vlang':
            continue
        following = None
        if k + 1 < len(found) and found[k + 1][1] == 'text':
            # 只认紧跟在后面的输出块（中间最多隔一行说明文字）
            gap = found[k + 1][0] - (line + code.count('\n') + 1)
            if gap <= 4:
                following = found[k + 1][3]
        yield line, rest, code, following


def slug(heading):
    text = heading.replace('`', '').strip().lower()
    return re.sub(r'[^\w\- ]', '', text).replace(' ', '-')


def anchors(path):
    found = set()
    counts = {}
    in_code = False
    for line in open(path, encoding='utf-8'):
        if line.startswith('```'):
            in_code = not in_code
            continue
        m = None if in_code else re.match(r'^#{1,6}\s+(.*?)\s*$', line)
        if m:
            base = slug(m.group(1))
            n = counts.get(base, 0)
            counts[base] = n + 1
            found.add(base if n == 0 else f'{base}-{n}')
    return found


def check_links(path, text):
    """Return a list of broken relative links in one Markdown file."""
    broken = []
    stripped = re.sub(r'```.*?```', '', text, flags=re.S)
    for target in re.findall(r'\]\(([^)\s]+)\)', stripped):
        if re.match(r'^[a-z]+:', target):
            continue
        file_part, _, anchor = target.partition('#')
        dest = os.path.normpath(os.path.join(os.path.dirname(path), file_part)) if file_part else path
        if not os.path.exists(dest):
            broken.append(target)
        elif anchor and dest.endswith('.md') and anchor not in anchors(dest):
            broken.append(target)
    return broken


def program_text(code):
    if re.search(r'^\s*func\s+main\s*\(', code, re.M):
        return code, True
    meaningful = [l for l in code.split('\n') if l.strip() and not l.strip().startswith('//')]
    if meaningful and TOP_LEVEL.match(meaningful[0]):
        return code + '\nfunc main() {}\n', False
    return 'func main() {\n' + code + '\n}\n', False


def main():
    args = sys.argv[1:]
    vlangc = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'vlangc')
    verbose = False
    files = []
    i = 0
    while i < len(args):
        if args[i] == '--vlangc':
            vlangc = os.path.abspath(args[i + 1])
            i += 2
            continue
        if args[i] == '-v':
            verbose = True
        else:
            files.append(args[i])
        i += 1
    failures = 0
    link_failures = 0
    total = 0
    with tempfile.TemporaryDirectory() as tmp:
        for path in files:
            text = open(path, encoding='utf-8').read()
            for target in check_links(path, text):
                print(f'FAIL {path}: broken link {target}')
                link_failures += 1
            for line, rest, code, expected in blocks(text):
                where = f'{path}:{line}'
                words = rest.split()
                if words[:1] == ['ignore']:
                    continue
                if words[:1] == ['module']:
                    target = os.path.join(tmp, words[1])
                    os.makedirs(os.path.dirname(target), exist_ok=True)
                    with open(target, 'w', encoding='utf-8') as f:
                        f.write(code + '\n')
                    continue
                total += 1
                source, runnable = program_text(code)
                src = os.path.join(tmp, f'ex{total}.vl')
                with open(src, 'w', encoding='utf-8') as f:
                    f.write(source)
                env = dict(os.environ, VLANG_CACHE='off')
                if words[:1] == ['error']:
                    r = subprocess.run([vlangc, '--check', src], capture_output=True, text=True, env=env)
                    if r.returncode == 0:
                        print(f'FAIL {where}: expected a compile error')
                        failures += 1
                    elif expected and expected.strip() not in r.stderr:
                        print(f'FAIL {where}: error does not contain {expected.strip()!r}\n{r.stderr}')
                        failures += 1
                    continue
                if words[:1] == ['warning']:
                    r = subprocess.run([vlangc, '--check', src], capture_output=True, text=True, env=env)
                    if r.returncode != 0 or 'warning:' not in r.stderr:
                        print(f'FAIL {where}: expected a warning and no error\n{r.stderr}')
                        failures += 1
                    elif expected and expected.strip() not in r.stderr:
                        print(f'FAIL {where}: warning does not contain {expected.strip()!r}\n{r.stderr}')
                        failures += 1
                    continue
                if not runnable:
                    r = subprocess.run([vlangc, '--check', src], capture_output=True, text=True, env=env)
                    if r.returncode != 0 or 'warning:' in r.stderr:
                        print(f'FAIL {where}: does not compile cleanly\n{r.stderr}')
                        failures += 1
                    continue
                exe = os.path.join(tmp, f'ex{total}')
                r = subprocess.run([vlangc, src, '-o', exe], capture_output=True, text=True, env=env)
                if r.returncode != 0:
                    print(f'FAIL {where}: does not compile\n{r.stderr}')
                    failures += 1
                    continue
                run = subprocess.run([exe], capture_output=True, text=True, timeout=30, cwd=tmp, input='')
                if expected is not None and run.stdout.rstrip('\n') != expected.rstrip('\n'):
                    print(f'FAIL {where}: output differs\n--- expected\n{expected}\n--- actual\n{run.stdout}')
                    failures += 1
                elif verbose:
                    print(f'ok   {where}')
    print(f'doctest: {total - failures}/{total} examples ok' + (f', {link_failures} broken links' if link_failures else ''))
    return 1 if failures or link_failures else 0


if __name__ == '__main__':
    sys.exit(main())
