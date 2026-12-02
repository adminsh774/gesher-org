#!/usr/bin/env python3
"""Regenerate the robust-walk exit status (N29 follow-up) source receipt after a reviewed change to its sources.

    python3 tools/net-tcp-priority/qualified/regenerate-robust-exit-status-source.py [BASELINE]

BASELINE is the commit on main that the transition starts from (default: the
baseline already recorded in the receipt). The script writes

    robust-exit-status-source.patch   the exact delta of the receipt's paths from BASELINE to the working tree
    robust-exit-status-source.json    BASELINE, the digests of both endpoints and of the patch

and updates the receipt's pin in SOURCE_TRANSITIONS of ../test-selected-policy.py.
Further arguments after BASELINE add paths to the transition. It decides
nothing: review the regenerated patch like any other source change, then run
test-selected-policy.py (and its --selftest). Pass a new BASELINE only when
main itself changed one of these sources and was merged into the branch.
"""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
FOLDER = Path(__file__).resolve().parent
POLICY = FOLDER.parent / 'test-selected-policy.py'
# The patch must hold the committed bytes on every platform.
os.environ.update(GIT_CONFIG_COUNT='1', GIT_CONFIG_KEY_0='core.autocrlf', GIT_CONFIG_VALUE_0='false')


def git(*arguments):
    return subprocess.check_output(['git', '-C', str(ROOT), *arguments])


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def newer_reversed(stem, path, data):
    """The working-tree bytes of PATH with every transition listed before STEM in SOURCE_TRANSITIONS reversed.

    The policy test reverses the newer transitions in list order, so the
    reviewed after-endpoint of a transition is the tree with exactly the
    transitions listed above it undone (never the raw working tree).
    """
    for other in re.findall(r"\('(tools/net-tcp-priority/qualified/[a-z0-9-]+-source)','[0-9a-f]{64}'\)",
                            POLICY.read_bytes().decode('utf-8')):
        if other == stem:
            break
        receipt = json.loads((ROOT / (other + '.json')).read_bytes())
        if path not in receipt['after_sha256']:
            continue
        patch = (ROOT / (other + '.patch')).read_bytes()
        sections = patch.split(b'diff --git ')[1:]
        section = b'diff --git ' + sections[sorted(receipt['after_sha256']).index(path)]
        with tempfile.TemporaryDirectory(prefix='gesher-regen-') as temporary:
            work = Path(temporary)
            (work / path).parent.mkdir(parents=True, exist_ok=True)
            (work / path).write_bytes(data)
            done = subprocess.run(['git', 'apply', '--reverse', '--unidiff-zero', '-'], input=section, cwd=work,
                                  capture_output=True)
            if done.returncode:
                raise SystemExit('cannot reverse ' + other + ' on ' + path + ': ' + done.stderr.decode())
            data = (work / path).read_bytes()
    return data


def delta(baseline, paths, endpoints):
    """git diff of PATHS from BASELINE to the given endpoint bytes, with the committed paths and blobs."""
    with tempfile.TemporaryDirectory(prefix='gesher-regen-') as temporary:
        work = Path(temporary)
        run = lambda *a: subprocess.check_output(['git', '-C', str(work), *a])
        run('init', '-q')
        run('config', 'core.autocrlf', 'false')
        for path in paths:
            (work / path).parent.mkdir(parents=True, exist_ok=True)
            (work / path).write_bytes(git('show', baseline + ':' + path))
        run('add', '-A')
        run('-c', 'user.name=x', '-c', 'user.email=x@x', 'commit', '-q', '-m', 'b')
        for path in paths:
            (work / path).write_bytes(endpoints[path])
        return run('-c', 'core.quotepath=false', 'diff', '--no-color', '--no-ext-diff', '--no-renames',
                   '--full-index', 'HEAD', '--', *paths)


def main():
    text = POLICY.read_bytes().decode('utf-8')
    receipt_path = FOLDER / 'robust-exit-status-source.json'
    previous = json.loads(receipt_path.read_bytes()) if receipt_path.exists() else {'after_sha256': {}}
    paths = sorted(set(previous['after_sha256']) | set(sys.argv[2:]))
    requested = sys.argv[1] if len(sys.argv) >= 2 else previous['baseline']
    baseline = git('rev-parse', '--verify', requested + '^{commit}').decode().strip()
    stem = 'tools/net-tcp-priority/qualified/robust-exit-status-source'
    endpoints = {path: newer_reversed(stem, path, (ROOT / path).read_bytes()) for path in paths}
    patch = delta(baseline, paths, endpoints)
    changed = [line.decode().split(' b/', 1)[1] for line in patch.splitlines()
               if line.startswith(b'diff --git ')]
    if changed != paths:
        raise SystemExit('these paths do not differ from the baseline, or are not listed: ' +
                         ', '.join(sorted(set(paths) ^ set(changed))))
    receipt = (json.dumps({
        'baseline': baseline,
        'before_sha256': {path: sha256(git('show', baseline + ':' + path)) for path in paths},
        'after_sha256': {path: sha256(endpoints[path]) for path in paths},
        'patch_sha256': sha256(patch),
        'native_runtime_approval': False,
    }, indent=2) + '\n').encode()
    (FOLDER / 'robust-exit-status-source.patch').write_bytes(patch)
    receipt_path.write_bytes(receipt)
    updated, count = re.subn(r"\('tools/net-tcp-priority/qualified/robust-exit-status-source','[^']*'\)",
                             "('tools/net-tcp-priority/qualified/robust-exit-status-source','" +
                             sha256(receipt) + "')", text, count=1)
    if count != 1:
        raise SystemExit('the process-shared futex entry of SOURCE_TRANSITIONS was not found in the policy')
    POLICY.write_bytes(updated.encode('utf-8'))
    print('baseline', baseline, 'paths', len(paths), 'patch bytes', len(patch),
          'receipt', sha256(receipt))


if __name__ == '__main__':
    main()
