#!/usr/bin/env python3
"""Write MANIFEST.json + MANIFEST.txt for a boot image directory.

Records every file's size and sha256 plus the dex2oat build identity (ART tag
from aosp.lock, number of patches under patches/, git commit), so a mismatched
runtime/image pair can be diagnosed from the artifact alone.

  python tools/boot-image/write-manifest.py --image-dir boot-image/framework/arm64 \
      --instruction-set arm64
"""
import argparse
import hashlib
import json
import os
import pathlib
import sys

FILES = ('boot.art', 'boot.oat', 'boot.vdex', 'boot-framework.art', 'boot-gesher-app.art')


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def art_tag(lock):
    for line in pathlib.Path(lock).read_text().splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[0] == 'tag':
            return parts[1]
    raise SystemExit('no "tag" line in %s' % lock)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--image-dir', required=True)
    ap.add_argument('--instruction-set', default='arm64')
    ap.add_argument('--lock', default='aosp.lock')
    ap.add_argument('--patches', default='patches')
    ap.add_argument('--commit', default=os.environ.get('GITHUB_SHA', 'unknown'))
    ap.add_argument('--require', nargs='*', default=list(FILES),
                    help='files that must exist (default: the five boot image files)')
    args = ap.parse_args()

    d = pathlib.Path(args.image_dir)
    missing = [f for f in args.require if not (d / f).is_file()]
    if missing:
        sys.exit('boot image files missing from %s: %s' % (d, ', '.join(missing)))

    files = {}
    for p in sorted(d.iterdir()):
        if p.is_file() and p.name not in ('MANIFEST.json', 'MANIFEST.txt'):
            files[p.name] = {'size': p.stat().st_size, 'sha256': sha256(p)}

    patch_count = sum(1 for _ in pathlib.Path(args.patches).rglob('*.patch'))
    manifest = {
        'instruction_set': args.instruction_set,
        'art_tag': art_tag(args.lock),
        'art_patch_count': patch_count,
        'gesher_commit': args.commit,
        'files': files,
    }
    (d / 'MANIFEST.json').write_text(json.dumps(manifest, indent=2, sort_keys=True) + '\n')
    lines = ['instruction_set %s' % manifest['instruction_set'],
             'art_tag %s' % manifest['art_tag'],
             'art_patch_count %d' % patch_count,
             'gesher_commit %s' % args.commit]
    lines += ['%s  %d  %s' % (v['sha256'], v['size'], k) for k, v in files.items()]
    (d / 'MANIFEST.txt').write_text('\n'.join(lines) + '\n')
    print('\n'.join(lines))


if __name__ == '__main__':
    main()
