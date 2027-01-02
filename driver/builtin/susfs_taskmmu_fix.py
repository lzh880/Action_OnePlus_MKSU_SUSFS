# -*- coding: utf-8 -*-
"""Fix SUSFS 50_add patch fuzz misplacement in fs/proc/task_mmu.c (6.12 GKI).

With -F 3 the show_smap hunk (SUSFS_IS_INODE_SUS_MAP early return) becomes a
context-free insertion and lands BEFORE "struct vm_area_struct *vma = v;"
inside show_smap -> "use of undeclared identifier 'vma'".

This script:
  1. deletes every misplaced SUSFS_IS_INODE_SUS_MAP early-return block (all
     occurrences, any function),
  2. re-inserts it into show_smap right after "struct mem_size_stats mss = {};".
Idempotent. Run from the kernel common/ tree (workflow runs it there).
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

    n_removed = len(BLOCK_RE.findall(s))
    if n_removed:
        s = BLOCK_RE.sub('', s)
        s = s.replace('\n\n\n\n', '\n\n')

    # locate show_smap
    m = None
    for mm in FUNC_RE.finditer(s):
        if mm.group(1) == 'show_smap':
            m = mm
            break
    if m is None:
        return 'no-show_smap'
    a, b = func_span(s, m)
    body = s[a:b]
    anchor = 'struct mem_size_stats mss = {};\n'
    i = body.find(anchor)
    if i < 0:
        return 'no-anchor'
    ins = i + len(anchor)
    body2 = body[:ins] + '\n' + BLOCK + body[ins:]
    s = s[:a] + body2 + s[b:]

    if s != orig:
        io.open(path, 'w', encoding='utf-8', newline='').write(s)
        return 'fixed(removed=%d)' % n_removed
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
