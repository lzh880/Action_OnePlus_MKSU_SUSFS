# -*- coding: utf-8 -*-
"""Fix SUSFS 50_add patch fuzz misplacement in fs/proc/task_mmu.c (6.12 GKI).

The show_smap hunk (SUSFS_IS_INODE_SUS_MAP early return) landed inside
show_smaps_rollup with fuzz 3 -> "use of undeclared identifier 'vma'".
This script moves it back:
  - delete the misplaced block from show_smaps_rollup
  - insert it into show_smap right after "struct mem_size_stats mss = {};"
Idempotent. Run from the kernel common/ tree (workflow inject step does cd common).
"""
import io
import os
import re
import sys

BLOCK_RE = re.compile(
    r'#ifdef CONFIG_KSU_SUSFS_SUS_MAP\n'
    r'\tif \(vma->vm_file\) \{\n'
    r'\t\tif \(SUSFS_IS_INODE_SUS_MAP\(file_inode\(vma->vm_file\)\)\)\n'
    r'\t\t\treturn 0;\n'
    r'\t\}\n'
    r'#endif // #ifdef CONFIG_KSU_SUSFS_SUS_MAP\n')

BLOCK = ('#ifdef CONFIG_KSU_SUSFS_SUS_MAP\n'
         '\tif (vma->vm_file) {\n'
         '\t\tif (SUSFS_IS_INODE_SUS_MAP(file_inode(vma->vm_file)))\n'
         '\t\t\treturn 0;\n'
         '\t}\n'
         '#endif // #ifdef CONFIG_KSU_SUSFS_SUS_MAP\n')

FUNC_RE = re.compile(r'^static int (show_smap|show_smaps_rollup)\(', re.M)


def func_span(s, m):
    start = m.start()
    end = s.find('\n}\n', start)
    if end < 0:
        end = len(s)
    return start, end + 3


def fix(path):
    s = io.open(path, encoding='utf-8', errors='replace', newline='').read()
    if not s:
        return 'empty'
    orig = s

    # 1) remove the misplaced block from show_smaps_rollup
    for m in list(FUNC_RE.finditer(s)):
        if m.group(1) != 'show_smaps_rollup':
            continue
        a, b = func_span(s, m)
        body = s[a:b]
        body2 = BLOCK_RE.sub('', body)
        body2 = body2.replace('\n\n\n', '\n\n')
        if body2 != body:
            s = s[:a] + body2 + s[b:]

    # 2) ensure show_smap has the block
    m = None
    for mm in FUNC_RE.finditer(s):
        if mm.group(1) == 'show_smap':
            m = mm
            break
    if m is not None:
        a, b = func_span(s, m)
        body = s[a:b]
        if not BLOCK_RE.search(body):
            anchor = 'struct mem_size_stats mss = {};\n'
            i = body.find(anchor)
            if i >= 0:
                ins = i + len(anchor)
                body2 = body[:ins] + '\n' + BLOCK + body[ins:]
                s = s[:a] + body2 + s[b:]

    if s != orig:
        io.open(path, 'w', encoding='utf-8', newline='').write(s)
        return 'fixed'
    return 'already'


def main():
    root = '.'
    argv = sys.argv[1:]
    if '--root' in argv:
        root = argv[argv.index('--root') + 1]
    p = os.path.join(root, 'fs/proc/task_mmu.c')
    if not os.path.exists(p):
        print('[taskmmu-fix] MISSING', p)
        sys.exit(1)
    try:
        r = fix(p)
    except Exception as e:  # noqa
        print('[taskmmu-fix] ERR', e)
        sys.exit(1)
    print('[taskmmu-fix] fs/proc/task_mmu.c ->', r)
    sys.exit(0)


if __name__ == '__main__':
    main()
