# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 The Gesher Authors
"""Assert the Windows installer installs per user, without admin rights.

The installer is per-user by design (PrivilegesRequired=lowest, HKCU-only
registry, per-user paths, no COM self-registration, WebView2's bootstrapper
run non-elevated so it installs per user). Nothing in CI installs as a
non-admin user, so a regression to an admin-required installer would ship
unnoticed: this static check pins the property. The `package` job runs it
before building the installer; see docs/agent-handbook.md section 9.2.
"""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[2]
ISS = ROOT / 'tools' / 'package' / 'gesher.iss'

# Machine-wide Inno Setup constants: none of these may appear.
MACHINE_CONSTANTS = ('{pf}', '{commonappdata}', '{sys}', '{win}', '{sd}',
                     '{commonprograms}', '{commondesktop}', '{commonstartup}',
                     '{commonfavorites}', '{commondocs}')
# Elevation requests: none of these may appear (case-insensitive).
ELEVATION = ('requireadministrator', 'highestavailable', 'runas',
             '-verb runas', 'shellexecuteex')


def check_iss(text):
    """Return the list of per-user violations in the installer script text."""
    violations = []
    setup = re.search(r'(?ms)^\[Setup\]\n(.*?)(?=^\[)', text)
    if setup is None:
        return ['[Setup] section not found']
    body = setup.group(1)
    if body.count('PrivilegesRequired=lowest') != 1:
        violations.append('PrivilegesRequired must be exactly lowest (once, in [Setup])')
    match = re.search(r'^DefaultDirName=(.*)$', body, re.M)
    if match is None or not match.group(1).strip().startswith('{localappdata}'):
        violations.append('DefaultDirName must be under {localappdata}')
    registry = re.search(r'(?ms)^\[Registry\]\n(.*?)(?=^\[)', text)
    if registry is not None:
        for line in registry.group(1).splitlines():
            root = re.search(r'Root:\s*(HKLM|HKCR|HKU)\b', line)
            if root:
                violations.append(f'Registry entry uses machine-wide root {root.group(1)}: {line.strip()}')
    files = re.search(r'(?ms)^\[Files\]\n(.*?)(?=^\[)', text)
    if files is not None:
        for line in files.group(1).splitlines():
            if re.search(r'\bregserver\b|\bregtypelib\b', line, re.I):
                violations.append(f'File entry self-registers (needs admin): {line.strip()}')
    lowered = text.lower()
    for constant in MACHINE_CONSTANTS:
        if constant in lowered:
            violations.append(f'Machine-wide install constant {constant} must not appear')
    for marker in ELEVATION:
        if marker in lowered:
            violations.append(f'Elevation request {marker!r} must not appear')
    return violations


def main(argv=None):
    path = Path(argv[1]) if argv and len(argv) > 1 else ISS
    violations = check_iss(path.read_text(encoding='utf-8'))
    if violations:
        for violation in violations:
            print(f'PER-USER VIOLATION: {violation}')
        return 1
    print(f'Installer installs per user without admin rights: {path}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
