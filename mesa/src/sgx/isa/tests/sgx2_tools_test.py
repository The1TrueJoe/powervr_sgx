# Copyright © 2026 Joseph Telaak
# Copyright © 2026 Andrew Haines
# SPDX-License-Identifier: MIT

"""sgx2-asm and sgx2-disasm over the USSE2 test lists.

Each list's instruction lines go through sgx2-asm in one run (hex and -b),
must give the words a line quotes, and must disassemble back to their text
through sgx2-disasm (-x and binary). A line's "page: <text>" (the text
docs/porting/cores/usse2-isa.md gives for the word) must match ours once
the items the page leaves out are dropped (PAGE_OMITS); "page-differs:"
lines are listed. Also checks the error paths.

   sgx2_tools_test.py <sgx2-asm> <sgx2-disasm> <list>...
"""

import os
import re
import struct
import subprocess
import sys
import tempfile

# Bracket items the page's texts leave out: skipinv throughout, and the
# loop listing's test fields (h12_15=n, chan=n, format select fmt).
PAGE_OMITS = (r'skipinv', r'fmt', r'h12_15=\d+', r'chan=\d+')


def run(cmd, data=None, text=True):
    return subprocess.run(cmd, input=data, capture_output=True, text=text)


def norm(s):
    return re.sub(r'\s+', ' ', s.strip())


def same_text(a, b):
    return norm(a) == norm(b)


def as_page(text):
    """our text with the items the page leaves out dropped"""
    m = re.match(r'^(.*?)\s*\[([^\[\]]*)\]$', text.strip())
    if not m:
        return norm(text)
    items = [i for i in m.group(2).split()
             if not any(re.fullmatch(p, i) for p in PAGE_OMITS)]
    return norm(m.group(1) + (' [' + ' '.join(items) + ']' if items else ''))


def check_list(asm, dis, path):
    fails, differs = [], []
    lines, want = [], []
    with open(path, encoding='utf-8') as f:
        for raw in f:
            t = raw.strip()
            if not t or t.startswith('#') or ' == ' in t or t.startswith('reject '):
                continue
            parts = [p.strip() for p in t.split(';')]
            text = parts[0]
            w = parts[1].split() if len(parts) > 1 else []
            lines.append(text)
            want.append(' '.join(w[:2]) if len(w) >= 2 else None)
            for p in parts[2:]:
                if p.startswith('page:'):
                    page = norm(p[5:])
                    if as_page(text) != page:
                        fails.append(f'{path}: {text}: the page writes {page!r}')
                elif p.startswith('page-differs:'):
                    differs.append(f'{" ".join(w[:2])}: ours {text!r}, '
                                   f'the page {norm(p[13:])!r}')

    src = '\n'.join(lines) + '\n'
    r = run([asm], src)
    if r.returncode:
        return [f'{path}: sgx2-asm failed: {r.stderr.strip()}'], differs, 0
    hexes = r.stdout.splitlines()
    if len(hexes) != len(lines):
        return [f'{path}: {len(lines)} lines gave {len(hexes)} words'], differs, 0
    for text, w, h in zip(lines, want, hexes):
        if w is not None and h != w:
            fails.append(f'{path}: {text}: {h}, expected {w}')

    r = run([dis, '-x'], r.stdout)
    texts = r.stdout.splitlines()
    if r.returncode or len(texts) != len(lines):
        fails.append(f'{path}: sgx2-disasm -x failed: {r.stderr.strip()}')
    else:
        for text, d in zip(lines, texts):
            if not same_text(text, d):
                fails.append(f'{path}: {text}: disassembles as {d}')

    rb = run([asm, '-b'], src.encode(), text=False)
    words = b''.join(struct.pack('<II', *(int(x, 16) for x in h.split()))
                     for h in hexes)
    if rb.returncode or rb.stdout != words:
        fails.append(f'{path}: sgx2-asm -b differs from the hex output')
    rd = run([dis], rb.stdout, text=False)
    if rd.returncode or rd.stdout.decode().splitlines() != texts:
        fails.append(f'{path}: sgx2-disasm on -b differs from -x')
    return fails, differs, len(lines)


def check_errors(asm, dis):
    fails = []
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, 'bad.s')
        with open(p, 'w') as f:
            f.write('nop\nfrob r0, r1\nnop [nosched]\n')
        r = run([asm, p])
        if (r.returncode != 1 or f'{p}:2: frob r0, r1:' not in r.stderr or
                len(r.stdout.splitlines()) != 2):
            fails.append(f'sgx2-asm on a bad line: {r.returncode} '
                         f'{r.stderr.strip()!r}')
    for tool in (asm, dis):
        for core, status in (('545', 2), ('x', 2), ('0', 2), ('544', 0),
                             ('sgx544', 0)):
            r = run([tool, '-c', core], '')
            if r.returncode != status:
                fails.append(f'{tool} -c {core}: status {r.returncode}')
    r = run([dis, '-x'], '00000000\n')
    if r.returncode != 1:
        fails.append('sgx2-disasm -x on one word: status 0')
    # a described class's word that matches no form is an error; a class
    # sgx2.xml doesn't describe prints as unknown
    r = run([dis, '-x'], '00000000 f9200400\n')
    if r.returncode != 1:
        fails.append('sgx2-disasm on a special-class word with no form: status 0')
    r = run([dis, '-x'], '00000000 b0300000\n')
    if r.returncode or r.stdout.strip() != 'unknown 0x00000000, 0xb0300000':
        fails.append(f'sgx2-disasm on class 0x16 h20-21 = 3: {r.stdout.strip()!r}')
    # the lane move decodes in both forms, not as unknown (gl_Position = a; the
    # compilers' coefficient load)
    for words, text in (('83000000 38801521',
                         'move.xy [db=1 d=0 sb=2 sv=0 c=0 rpt=1 h5=1 h11=0]'),
                        ('f3f7c2cc 38c04da0', 'movp.xy [db=0 d=61 sb=3 s=12 rpt=0]')):
        r = run([dis, '-x'], words + '\n')
        if r.returncode or ' '.join(r.stdout.split()) != text:
            fails.append(f'sgx2-disasm on the lane move: {r.stdout.strip()!r}')
    return fails


def main():
    asm, dis, lists = sys.argv[1], sys.argv[2], sys.argv[3:]
    fails, differs, count = [], [], 0
    for path in lists:
        f, d, n = check_list(asm, dis, path)
        fails += f
        differs += d
        count += n
    fails += check_errors(asm, dis)
    for d in differs:
        print(f'page differs: {d}', file=sys.stderr)
    for f in fails:
        print(f, file=sys.stderr)
    print(f'{count} instructions through the tools, {len(fails)} failures',
          file=sys.stderr)
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
