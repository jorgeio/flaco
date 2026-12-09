#!/usr/bin/env python3
"""Token check for a readability change: compares the C tokens of a file at a git revision with
the working copy, comments and layout left out. Allowed differences: braces added around
single statements (clang-format's InsertBraces) and identifiers renamed consistently (each old
name always becomes the same new one). Anything else is printed and fails. Covers code that no
build of tools/gate/objcode.sh compiles (other #if branches, other systems).
    python3 tools/gate/tokens.py REV FILE...        e.g. tools/gate/tokens.py v0.1.0 src/flaco.c
"""
import difflib, re, subprocess, sys

TOK = re.compile(r'''
    (?P<ws>\s+) | (?P<cm>/\*.*?\*/|//[^\n]*) |
    (?P<str>"(?:\\.|[^"\\\n])*"|'(?:\\.|[^'\\\n])*') |
    (?P<num>\.?\d(?:[eEpP][+-]|[\w.])*) |
    (?P<id>[A-Za-z_]\w*) |
    (?P<pun>\#\#|<<=|>>=|\.\.\.|->|\+\+|--|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%&|^]=|\\\n|[^\s\w])
''', re.S | re.X)

def tokens(text):
    out = []
    for m in TOK.finditer(text):
        k = m.lastgroup
        if k in ('ws', 'cm') or m.group() == '\\\n':
            continue
        out.append((k, m.group()))
    return out

def main():
    rev, files = sys.argv[1], sys.argv[2:]
    bad = 0
    for f in files:
        old = tokens(subprocess.run(['git', 'show', f'{rev}:{f}'], capture_output=True, text=True, check=True).stdout)
        new = tokens(open(f).read())
        renames, braces = {}, 0
        sm = difflib.SequenceMatcher(None, [t[1] for t in old], [t[1] for t in new], autojunk=False)
        for op, a0, a1, b0, b1 in sm.get_opcodes():
            if op == 'equal':
                continue
            o, n = old[a0:a1], new[b0:b1]
            if op == 'insert' and all(t[1] in '{}' for t in n):
                braces += len(n); continue
            if op == 'replace' and len(o) == len(n) and all(x[0] == y[0] == 'id' for x, y in zip(o, n)):
                ok = True
                for x, y in zip(o, n):
                    if renames.setdefault(x[1], y[1]) != y[1]:
                        ok = False
                if ok:
                    continue
            bad += 1
            print(f'{f}: {op}: {" ".join(t[1] for t in o)[:200]!r} -> {" ".join(t[1] for t in n)[:200]!r}')
        # a renamed identifier must be renamed everywhere: no old name left where the new one is used
        for x, y in renames.items():
            left = sum(1 for t in new if t[1] == x)
            if left:
                print(f'{f}: {x} -> {y} renamed in some places, {left} left as {x}')
                bad += 1
        print(f'{f}: {len(new)} tokens; braces added: {braces}; renamed: {len(renames)}'
              + ''.join(f'\n    {x} -> {y}' for x, y in sorted(renames.items())))
    sys.exit(1 if bad else 0)

main()
