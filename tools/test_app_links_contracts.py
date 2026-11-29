#!/usr/bin/env python3
"""Run the production App Links verifier and domain verification state on a host JVM.

AppLinkVerifier, DomainVerifications and PasskeyJson are compiled unchanged with the
contracts in tests/app-links. Statement lists come from a local HTTPS server whose
throwaway certificate (generated here with keytool) only the test's connector trusts;
packages and verification results of the state contracts are explicit fixtures
(docs/app-links.md). Use --source-ref to run the contracts against another revision.
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCES = [
    "app/java/com/gesher/server/AppLinkVerifier.java",
    "app/java/com/gesher/server/DomainVerifications.java",
    "app/java/com/gesher/server/PasskeyJson.java",
]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-ref")
    parser.add_argument("--java-home", default=os.environ.get("JAVA_HOME"))
    args = parser.parse_args()
    executable = lambda name: str(Path(args.java_home) / "bin" / name) if args.java_home else name
    with tempfile.TemporaryDirectory(prefix="gesher-app-links-") as temporary:
        work = Path(temporary)
        sources = []
        for relative in SOURCES:
            path = ROOT / relative
            if args.source_ref:
                path = work / "src" / Path(relative).name
                path.parent.mkdir(exist_ok=True)
                path.write_bytes(subprocess.check_output(
                    ["git", "show", args.source_ref + ":" + relative], cwd=ROOT))
            sources.append(str(path))
        sources.append(str(ROOT / "tests/app-links/AppLinksContracts.java"))
        classes = work / "classes"
        subprocess.run([executable("javac"), "--release", "17", "-encoding", "UTF-8",
                        "-Xlint:all,-serial", "-Werror", "-d", str(classes), *sources],
                       check=True, timeout=120)
        keystore = work / "fixture.p12"
        password = "fixture-only"
        subprocess.run([executable("keytool"), "-genkeypair", "-alias", "assetlinks-fixture",
                        "-keyalg", "EC", "-groupname", "secp256r1", "-dname", "CN=127.0.0.1",
                        "-ext", "san=ip:127.0.0.1", "-validity", "2", "-storetype", "PKCS12",
                        "-keystore", str(keystore), "-storepass", password, "-keypass", password],
                       check=True, timeout=60, stdout=subprocess.DEVNULL)
        state = work / "state"
        state.mkdir()
        subprocess.run([executable("java"), "-Djava.io.tmpdir=" + str(work), "-cp", str(classes),
                        "com.gesher.server.AppLinksContracts", str(keystore), password, str(state)],
                       check=True, timeout=180)


if __name__ == "__main__":
    main()
