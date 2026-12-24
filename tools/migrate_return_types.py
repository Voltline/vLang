#!/usr/bin/env python3
"""Migrate code written when an omitted return type meant `int`.

A function or method without `-> T` now returns nothing. Where such a function
still returns a value, the compiler reports the type; this tool adds `-> T` to
the enclosing declaration so the program keeps its meaning.

Usage: migrate_return_types.py [--vlangc PATH] [--target TRIPLE] FILE...
Rewrites the files in place (and the modules they import that need it) and
prints each changed file. Run it again after reading the diff if a file still
fails: anonymous functions are left for you to fix by hand.
"""
import argparse
import os
import re
import subprocess
import sys

ERROR = re.compile(r'^(?P<file>[^:\n]+):(?P<line>\d+):(?P<col>\d+): error: \[语义分析\] 函数没有声明返回类型，不能返回值；'
                   r'要返回 (?P<type>.+?) 请在参数列表后写')
HEADER = re.compile(r'^\s*(?:override\s+)?(?:func\s+[A-Za-z_]\w*\s*(?:<[^>{]*>)?|operator\s*\S+?)\s*\(')


def add_return_type(lines, line_no, type_name):
    """Add `-> type_name` to the nearest declaration above line_no (1-based). Returns the header index or None."""
    for i in range(line_no - 1, -1, -1):
        if not HEADER.match(lines[i]):
            continue
        # skip a nested function that closed before the error line (braces in strings are rare enough here)
        depth = sum(line.count('{') - line.count('}') for line in lines[i:line_no - 1])
        if depth <= 0:
            continue
        brace = lines[i].find('{')
        head = lines[i] if brace < 0 else lines[i][:brace]
        if '->' in head:
            return None  # already declared; the error is inside a nested function
        close = head.rfind(')')
        if close < 0:
            return None
        lines[i] = lines[i][:close + 1] + ' -> ' + type_name + lines[i][close + 1:]
        return i
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--vlangc', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'vlangc'))
    parser.add_argument('--target')
    parser.add_argument('files', nargs='+')
    args = parser.parse_args()
    changed = set()
    for path in args.files:
        for _ in range(20):  # one header per file and round; errors move as lines change
            command = [args.vlangc, '--check', path]
            if args.target:
                command[1:1] = ['--target', args.target]
            output = subprocess.run(command, capture_output=True, text=True).stdout
            output += subprocess.run(command, capture_output=True, text=True).stderr
            fixes = {}
            for line in output.splitlines():
                match = ERROR.match(line)
                if match:
                    fixes.setdefault(match['file'], []).append((int(match['line']), match['type']))
            progress = False
            for file, spots in fixes.items():
                with open(file, encoding='utf-8') as f:
                    lines = f.read().split('\n')
                done = set()
                for line_no, type_name in spots:
                    header = add_return_type(lines, line_no, type_name)
                    if header is not None and header not in done:
                        done.add(header)
                        progress = True
                        break  # line numbers stay valid; the next round finds the rest
                if done:
                    with open(file, 'w', encoding='utf-8') as f:
                        f.write('\n'.join(lines))
                    changed.add(file)
            if not progress:
                break
    for file in sorted(changed):
        print(file)
    return 0


if __name__ == '__main__':
    sys.exit(main())
