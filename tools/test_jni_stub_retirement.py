#!/usr/bin/env python3
"""Run the production JNI entry-stub cache and its retirement on a host boundary.

The cache keeps one stub per native function address. When the loader withdraws
a library it tells the cache (elf_loader.h's unload observer), so a library
mapped at the same address later, of either architecture, gets fresh stubs.
The stubs are never executed here: this checks which stub a lookup returns
and what it targets, not a JNI call through translated code on Windows.
"""
import argparse
import hashlib
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'c++'))
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    source = (ROOT / 'compat/bionic/jni_bridge.cc').read_text(encoding='utf-8')
    start, end = 'std::mutex g_stub_mutex;', '// --- parameter types, for the va_list forms'
    if source.count(start) != 1 or source.count(end) != 1:
        raise ValueError('production stub cache boundaries changed')
    implementation = source[source.index(start):source.index(end)]
    if 'void ForgetCodeStubs(' not in implementation:
        raise ValueError('the stub cache has no retirement entry')
    registration = '(gesher::elf::SetUnloadObserver(&ForgetCodeStubs), true)'
    if source.count(registration) != 1:
        raise ValueError('the stub cache is not registered with the loader')
    loader = (ROOT / 'compat/elf/elf_loader.cc').read_text(encoding='utf-8')
    if loader.count('observer(library->base, library->map_size);') != 1:
        raise ValueError('the loader does not report a withdrawn library')
    fixture = (ROOT / 'tests/native/jni_stub_retirement_host.cc.in').read_text(encoding='utf-8')
    if fixture.count('@STUB_CACHE@') != 1:
        raise ValueError('stub cache fixture marker changed')
    print('stub cache production SHA256 ' + hashlib.sha256(implementation.encode()).hexdigest(),
          flush=True)
    with tempfile.TemporaryDirectory(prefix='gesher-jni-stubs-') as temporary:
        work = Path(temporary)
        generated, binary = work / 'stubs.cc', work / 'stubs'
        generated.write_text(fixture.replace('@STUB_CACHE@', implementation), encoding='utf-8')
        command = shlex.split(args.cxx) + [
            '-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-pthread',
            str(generated), '-o', str(binary)]
        if args.sanitize:
            command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-fno-omit-frame-pointer']
        subprocess.run(command, check=True, timeout=120)
        return subprocess.run([str(binary)], check=False, timeout=60).returncode


if __name__ == '__main__':
    raise SystemExit(main())
