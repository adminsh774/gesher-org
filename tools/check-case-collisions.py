#!/usr/bin/env python3
"""Fail if any checked-out AOSP project has paths that collide on a case-insensitive
(or Unicode-normalising) filesystem, among the files its sparse set puts on disk.

    tools/check-case-collisions.py [aosp dir]    (default $AOSP_DIR or third_party/aosp)

Reads each project's HEAD tree with `git ls-tree` (no blobs fetched), keeps the paths the
project's sparse-checkout patterns include (gitignore syntax, evaluated by git itself) and
reports groups that differ only by case or Unicode normalisation. Linux-tested only.
"""
import os, subprocess, sys, tempfile, unicodedata, collections

def git(*a, cwd=None, inp=None):
    return subprocess.run(['git', *a], cwd=cwd, input=inp, capture_output=True, check=True)

def sparse_patterns(proj):
    r = subprocess.run(['git', '-C', proj, 'config', '--bool', 'core.sparseCheckout'],
                       capture_output=True, text=True)
    if r.stdout.strip() != 'true':
        return None
    return git('-C', proj, 'sparse-checkout', 'list').stdout.decode().split('\n')

def included(paths, patterns):
    if patterns is None:
        return paths
    d = tempfile.mkdtemp()
    git('init', '-q', d)
    open(os.path.join(d, '.git/info/exclude'), 'w').write('\n'.join(p for p in patterns if p) + '\n')
    out = subprocess.run(['git', '-C', d, 'check-ignore', '--no-index', '--stdin'],
                         input='\n'.join(paths) + '\n', capture_output=True, text=True).stdout
    keep = set(out.split('\n'))
    return [p for p in paths if p in keep]

def main():
    root = sys.argv[1] if len(sys.argv) > 1 else os.environ.get('AOSP_DIR', 'third_party/aosp')
    bad = 0
    for dirpath, dirs, files in os.walk(root):
        if '.git' in dirs:
            dirs[:] = []
            names = git('-C', dirpath, 'ls-tree', '-r', '-z', '--name-only', 'HEAD').stdout.decode(
                'utf-8', 'surrogateescape').split('\0')
            paths = included([n for n in names if n], sparse_patterns(dirpath))
            groups = collections.defaultdict(set)
            for p in paths:
                groups[unicodedata.normalize('NFC', p).casefold()].add(p)
            for g in groups.values():
                if len(g) > 1:
                    bad += 1
                    print('COLLISION in %s: %s' % (os.path.relpath(dirpath, root), sorted(g)))
    sys.exit(1 if bad else 0)

main()
