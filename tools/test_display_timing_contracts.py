#!/usr/bin/env python3
# Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0
"""Build and run tests/native/display_timing_test.cc (roadmap #56 G07).

On any host: the platform-independent display timing helpers. With a Windows
compiler (--windows-cxx), also the production VsyncSource (display_timing.cc)
linked into a Windows executable; --live runs it against this machine's display
(the vertical blank of the monitor and the refresh rate Windows reports).
"""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'c++'))
    parser.add_argument('--windows-cxx', help='an llvm-mingw clang++ for the Windows build')
    parser.add_argument('--jni-include', type=Path, help="AOSP libnativehelper's include_jni")
    parser.add_argument('--live', action='store_true', help='run the Windows build on this machine')
    parser.add_argument('--output', type=Path, help='keep the Windows executable here')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='gesher-display-timing-') as temporary:
        work = Path(temporary)
        host = work / 'display_timing_test'
        subprocess.run(shlex.split(args.cxx) + ['-std=c++20', '-O2', '-Wall', '-Wextra', '-Werror',
                       '-I', str(ROOT), str(ROOT / 'tests/native/display_timing_test.cc'),
                       str(ROOT / 'compat/bionic/display_timing_core.cc'), '-o', str(host)],
                       check=True, timeout=120)
        subprocess.run([str(host)], check=True, timeout=30)
        if not args.windows_cxx:
            return 0
        if args.jni_include is None:
            parser.error('--windows-cxx needs --jni-include')
        stub = work / 'include/nativehelper'
        stub.mkdir(parents=True)
        # The production macro wraps a JNI function for ART's calling convention;
        # this fixture never calls the JNI entry.
        (stub / 'jni_macros.h').write_text('#define NATIVEHELPER_SYSV_JNI_ENTRY(f) reinterpret_cast<void*>(&f)\n')
        exe = args.output.resolve() if args.output else work / 'display_timing_test.exe'
        exe.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(shlex.split(args.windows_cxx) + [
            '-std=c++20', '-O2', '-Wall', '-Wextra', '-Werror', '-static', '-DGESHER_DISPLAY_TIMING_LIVE',
            '-DWIN32_LEAN_AND_MEAN', '-DNOMINMAX', '-DNOGDI', '-D_WIN32_WINNT=0x0A00', '-DWINVER=0x0A00',
            '-I', str(ROOT), '-I', str(ROOT / 'compat/posix/include'), '-I', str(work / 'include'),
            '-I', str(args.jni_include),
            str(ROOT / 'tests/native/display_timing_test.cc'),
            str(ROOT / 'compat/bionic/display_timing.cc'), str(ROOT / 'compat/bionic/display_timing_core.cc'),
            '-luser32', '-lpthread', '-o', str(exe)], check=True, timeout=180)
        print('display timing: Windows build of the production source passed', flush=True)
        if args.live:
            return subprocess.run([str(exe), 'live'], check=False, timeout=60).returncode
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
