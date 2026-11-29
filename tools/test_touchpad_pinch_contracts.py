#!/usr/bin/env python3
"""Run production touchpad pinch translation and popup routing on host seams."""
import argparse
import hashlib
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def block(source, signature):
    start = source.index(signature)
    end = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def pinch_constants(source):
    start = source.index('constexpr float kInitialPinchHalfSpan')
    end = source.index('\n\n', start)
    return source[start:end]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'c++'))
    args = parser.parse_args()

    translate = (ROOT / 'compat/input/translate.cc').read_text()
    header = (ROOT / 'compat/hwui/window/gesher_window.h').read_text()
    popup = (ROOT / 'compat/hwui/window/gesher_popup.cc').read_text()

    values = {
        '@EVENT@': block(header, 'struct WindowEvent') + ';',
        '@CONSTANTS@': pinch_constants(translate),
        '@IS_COALESCIBLE@': block(translate, 'bool AndroidEvent::IsCoalescibleMove('),
        '@MOUSE_MOTION@': block(translate, 'AndroidEvent Translator::MouseMotion('),
        '@MOUSE@': block(translate, 'void Translator::Mouse('),
        '@PINCH_MOTION@': block(translate, 'AndroidEvent Translator::PinchMotion('),
        '@PINCH_EVENT@': block(translate, 'void Translator::PinchEvent('),
        '@CANCEL_PINCH@': block(translate, 'void Translator::CancelPinch('),
        '@TRANSLATE@': block(translate, 'void Translator::Translate('),
        '@IS_INPUT@': block(translate, 'bool Translator::IsInput('),
        '@IS_POINTER@': block(popup, 'bool IsPointer('),
        '@IS_KEY@': block(popup, 'bool IsKey('),
        '@ROUTE@': block(popup, 'bool Window::RouteEvent('),
    }
    template = (ROOT / 'tests/input/touchpad_pinch_host.cc.in').read_text()
    for key, value in values.items():
        if template.count(key) != 1:
            raise ValueError(key)
        template = template.replace(key, value)
    print('touchpad pinch sources SHA256', hashlib.sha256(
        (translate + header + popup).encode()).hexdigest(), flush=True)
    with tempfile.TemporaryDirectory(prefix='gesher-touchpad-pinch-') as temp:
        source, executable = Path(temp) / 'probe.cc', Path(temp) / 'probe'
        source.write_text(template)
        command = shlex.split(args.cxx) + ['-std=c++20', '-O1', '-g', '-Wall',
            '-Wextra', '-Werror', '-pthread', str(source), '-o', str(executable)]
        if args.sanitize:
            command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-fno-omit-frame-pointer']
        subprocess.run(command, check=True, timeout=120)
        return subprocess.run([str(executable)], timeout=30).returncode


if __name__ == '__main__':
    raise SystemExit(main())
