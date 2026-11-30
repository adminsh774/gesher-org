# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 The Gesher Authors
"""Tests for tools/ci/verify_installer_per_user.py."""
import tempfile
import unittest
from pathlib import Path

import verify_installer_per_user as per_user

ROOT = Path(__file__).resolve().parents[2]
ISS = ROOT / 'tools' / 'package' / 'gesher.iss'


class VerifyInstallerPerUser(unittest.TestCase):
    def test_real_installer_is_per_user(self):
        self.assertEqual(per_user.check_iss(ISS.read_text(encoding='utf-8')), [])

    def test_privileges_required_must_be_lowest(self):
        text = ISS.read_text(encoding='utf-8').replace(
            'PrivilegesRequired=lowest', 'PrivilegesRequired=admin')
        violations = per_user.check_iss(text)
        self.assertEqual(len(violations), 1)
        self.assertIn('PrivilegesRequired', violations[0])

    def test_default_dir_must_be_per_user(self):
        text = ISS.read_text(encoding='utf-8').replace(
            'DefaultDirName={localappdata}\\Programs\\Gesher',
            'DefaultDirName={pf}\\Gesher')
        violations = per_user.check_iss(text)
        self.assertTrue(any('DefaultDirName' in v for v in violations))
        self.assertTrue(any('{pf}' in v for v in violations))

    def test_machine_wide_registry_root_is_rejected(self):
        text = ISS.read_text(encoding='utf-8').replace(
            'Root: HKCU; Subkey: "Software\\Classes\\.apk"',
            'Root: HKLM; Subkey: "Software\\Classes\\.apk"', 1)
        violations = per_user.check_iss(text)
        self.assertEqual(len(violations), 1)
        self.assertIn('HKLM', violations[0])

    def test_self_registration_is_rejected(self):
        text = ISS.read_text(encoding='utf-8').replace(
            'Source: "{#BuildDir}\\gesher_shellext.dll"; DestDir: "{app}"; Flags: ignoreversion',
            'Source: "{#BuildDir}\\gesher_shellext.dll"; DestDir: "{app}"; Flags: ignoreversion regserver')
        violations = per_user.check_iss(text)
        self.assertEqual(len(violations), 1)
        self.assertIn('self-registers', violations[0])

    def test_elevation_request_is_rejected(self):
        text = ISS.read_text(encoding='utf-8') + '\n; requireAdministrator\n'
        violations = per_user.check_iss(text)
        self.assertEqual(len(violations), 1)
        self.assertIn('Elevation', violations[0])

    def test_main_reports_pass_and_fail(self):
        self.assertEqual(per_user.main([per_user.__file__, str(ISS)]), 0)
        broken = ISS.read_text(encoding='utf-8').replace(
            'PrivilegesRequired=lowest', 'PrivilegesRequired=admin')
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir) / 'broken.iss'
            tmp.write_text(broken, encoding='utf-8')
            self.assertEqual(per_user.main([per_user.__file__, str(tmp)]), 1)


if __name__ == '__main__':
    unittest.main()
