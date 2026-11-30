#!/usr/bin/env python3
"""Regenerate the process-shared futex (N29) source receipt after a reviewed change to its sources.

    python3 tools/net-tcp-priority/qualified/regenerate-pshared-futex-source.py [BASELINE]

BASELINE is the commit on main that the transition starts from (default: the
baseline already recorded in the receipt). The script writes

    pshared-futex-source.patch   the exact delta of the receipt's paths from BASELINE to the working tree
    pshared-futex-source.json    BASELINE, the digests of both endpoints and of the patch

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

ROOT = Path(__file__).resolve().parents[3]
FOLDER = Path(__file__).resolve().parent
POLICY = FOLDER.parent / 'test-selected-policy.py'
# The patch must hold the committed bytes on every platform.
os.environ.update(GIT_CONFIG_COUNT='1', GIT_CONFIG_KEY_0='core.autocrlf', GIT_CONFIG_VALUE_0='false')


def git(*arguments):
    return subprocess.check_output(['git', '-C', str(ROOT), *arguments])


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def main():
    text = POLICY.read_bytes().decode('utf-8')
    receipt_path = FOLDER / 'pshared-futex-source.json'
    previous = json.loads(receipt_path.read_bytes())
    paths = sorted(set(previous['after_sha256']) | set(sys.argv[2:]))
    requested = sys.argv[1] if len(sys.argv) >= 2 else previous['baseline']
    baseline = git('rev-parse', '--verify', requested + '^{commit}').decode().strip()
    patch = git('-c', 'core.quotepath=false', 'diff', '--no-color', '--no-ext-diff', '--no-renames',
                '--full-index', baseline, '--', *paths)
    changed = [line.decode().split(' b/', 1)[1] for line in patch.splitlines()
               if line.startswith(b'diff --git ')]
    if changed != paths:
        raise SystemExit('these paths do not differ from the baseline, or are not listed: ' +
                         ', '.join(sorted(set(paths) ^ set(changed))))
    receipt = (json.dumps({
        'baseline': baseline,
        'before_sha256': {path: sha256(git('show', baseline + ':' + path)) for path in paths},
        'after_sha256': {path: sha256((ROOT / path).read_bytes()) for path in paths},
        'patch_sha256': sha256(patch),
        'native_runtime_approval': False,
    }, indent=2) + '\n').encode()
    (FOLDER / 'pshared-futex-source.patch').write_bytes(patch)
    receipt_path.write_bytes(receipt)
    updated, count = re.subn(r"\('tools/net-tcp-priority/qualified/pshared-futex-source','[^']*'\)",
                             "('tools/net-tcp-priority/qualified/pshared-futex-source','" +
                             sha256(receipt) + "')", text, count=1)
    if count != 1:
        raise SystemExit('the process-shared futex entry of SOURCE_TRANSITIONS was not found in the policy')
    POLICY.write_bytes(updated.encode('utf-8'))
    print('baseline', baseline, 'paths', len(paths), 'patch bytes', len(patch),
          'receipt', sha256(receipt))


if __name__ == '__main__':
    main()
