#!/usr/bin/env python3
# Copyright (C) 2026 The Gesher Authors
# SPDX-License-Identifier: Apache-2.0
"""Host contracts of the print service's Binder stub (docs/print.md).

The print service is a StandIn, which serves other processes only through the
stub app/gen/StubGen.java generates for each interface in app/build.sh's StubGen
list. This test takes that list and the unchanged StubGen and StandIn sources,
generates IPrintManager's stub from AOSP's own android-16 classes (Robolectric
android-all, tools/android_all.py), compiles it with StandIn on JDK 21 and checks,
by reflection without running native code, that it is the class StandIn loads and
that it serves IPrintManager (tests/print/PrintStubContracts.java.in).

--source-ref REF takes app/build.sh, StubGen and StandIn from REF: on upstream
6460d0e, whose StubGen list lacks android.print.IPrintManager, it must fail
(negative control).
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import android_all  # noqa: E402
import check_standin_stubs  # noqa: E402

INTERFACE = 'android.print.IPrintManager'
SOURCES = {'build_sh': 'app/build.sh', 'stubgen': 'app/gen/StubGen.java',
           'standin': 'app/java/com/gesher/server/StandIn.java'}
CONTRACTS = ROOT / 'tests/print/PrintStubContracts.java.in'


def source(path: str, ref: str | None) -> bytes:
    if ref is None:
        return (ROOT / path).read_bytes()
    shown = subprocess.run(['git', 'show', f'{ref}:{path}'], cwd=ROOT, capture_output=True)
    if shown.returncode != 0:
        raise SystemExit(f'FAIL: {path} does not exist at {ref}')
    return shown.stdout


def run(command: list[str]) -> bool:
    return subprocess.run(command).returncode == 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--java-home', type=Path, default=os.environ.get('JAVA_HOME'))
    parser.add_argument('--android-all', type=Path, help='a local android-all jar (verified)')
    parser.add_argument('--source-ref', help='git ref to take the production sources from')
    args = parser.parse_args()
    bin_dir = (args.java_home / 'bin') if args.java_home else None
    javac = str(bin_dir / 'javac') if bin_dir else 'javac'
    java = str(bin_dir / 'java') if bin_dir else 'java'
    files = {name: source(path, args.source_ref) for name, path in SOURCES.items()}

    listed = check_standin_stubs.stubgen_interfaces(files['build_sh'].decode('utf-8'))
    if INTERFACE not in listed:
        print(f'FAIL: {INTERFACE} is not in the StubGen list of app/build.sh: the print '
              'service has no stub and answers only its own process', flush=True)
        return 1
    print(f'PASS  {INTERFACE} is in the StubGen list of app/build.sh', flush=True)

    jar = str(android_all.jar(args.android_all))
    with tempfile.TemporaryDirectory(prefix='gesher-print-stub-') as temporary:
        work = Path(temporary)
        stubgen = work / 'StubGen.java'
        stubgen.write_bytes(files['stubgen'])
        generated = work / 'gen'
        # As app/build.sh runs it: reflection links framework classes the JDK cannot verify.
        if not run([java, '-XX:+UnlockDiagnosticVMOptions', '-XX:-BytecodeVerificationRemote',
                    '-cp', jar, str(stubgen), str(generated), 'com.gesher.server.stub',
                    INTERFACE]):
            print('FAIL: StubGen', flush=True)
            return 1
        standin = work / 'src/com/gesher/server/StandIn.java'
        standin.parent.mkdir(parents=True)
        standin.write_bytes(files['standin'])
        contracts = work / 'src/PrintStubContracts.java'
        contracts.write_bytes(CONTRACTS.read_bytes())
        classes = work / 'classes'
        stub = generated / 'com/gesher/server/stub/IPrintManagerStub.java'
        if not run([javac, '-source', '17', '-target', '17', '-encoding', 'UTF-8', '-nowarn',
                    '-Xmaxwarns', '0', '-cp', jar, '-d', str(classes), str(stub),
                    str(standin), str(contracts)]):
            print('FAIL: the generated stub does not compile against android-16', flush=True)
            return 1
        if not run([java, '-Xmx256m', '-cp', os.pathsep.join([str(classes), jar]),
                    'PrintStubContracts']):
            return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
