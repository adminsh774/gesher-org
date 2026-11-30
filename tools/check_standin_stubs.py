"""Fail when a StandIn service would silently lose its cross-process Binder.

StandIn (app/java/com/gesher/server/StandIn.java) serves an AIDL interface through
the concrete stub that app/gen/StubGen.java generates into com.gesher.server.stub.
The stub is found by the interface's simple name. When StubGen was not asked for
it (the list in app/build.sh), StandIn quietly falls back to a plain Binder that
answers only callers in its own process, so a call from another app process never
reaches the service. This check reads the sources and requires a generated stub
for every interface wrapped with StandIn.of/ofStrictDefaults and for every direct
`new com.gesher.server.stub.IFooStub(...)`, except the interfaces listed in
SAME_PROCESS_ONLY, which by design are never registered with the system server.

Usage: python3 tools/check_standin_stubs.py [--root REPO]
"""
import argparse
from dataclasses import dataclass
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
BUILD_SCRIPT = Path("app/build.sh")
JAVA_SOURCES = Path("app/java")
STUB_PACKAGE = "com.gesher.server.stub"

# Interfaces StandIn wraps that never cross a process, so the plain-Binder fallback
# is the intended behavior. Each entry names where the Binder is published.
SAME_PROCESS_ONLY = {
    "android.os.IServiceManager":
        "Services.installInProcess: the single-process ServiceManager replacement",
    "android.hardware.ICameraService":
        "CameraService.installInProcess: media.camera lives in each app process's cache",
    "android.hardware.camera2.ICameraDeviceUser":
        "returned by the in-process ICameraService to its own process",
    "android.view.accessibility.IAccessibilityManager":
        "AccessibilityService.installInProcess: served in each app process's cache",
}

COMMENT_OR_STRING = re.compile(
    r'//[^\n]*|/\*[\s\S]*?\*/|"""[\s\S]*?"""|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'')
IMPORT = re.compile(r'\bimport\s+([\w.]+)\s*;')
STANDIN_WRAP = re.compile(
    r'\bStandIn\s*\.\s*(?:of|ofStrictDefaults)\s*\(\s*([\w.]+?)\s*\.\s*class\b')
DIRECT_STUB = re.compile(r'\bcom\s*\.\s*gesher\s*\.\s*server\s*\.\s*stub\s*\.\s*(\w+)Stub\b')
JAVA_CLASS_NAME = re.compile(r'[A-Za-z_$][\w$]*(?:\.[A-Za-z_$][\w$]*)+')


@dataclass(frozen=True)
class StubUse:
    """A place in app/java that needs a generated stub for `interface`."""
    interface: str      # fully qualified, or the unresolved source spelling
    resolved: bool
    path: Path
    line: int
    kind: str           # "StandIn" or "direct stub"

    def where(self):
        return f"{self.path.as_posix()}:{self.line}"


def blank_comments_and_strings(text):
    """Replaces comments and literals with spaces, keeping line numbers."""
    return COMMENT_OR_STRING.sub(
        lambda m: "".join("\n" if c == "\n" else " " for c in m[0]), text)


def line_of(text, offset):
    return text.count("\n", 0, offset) + 1


def stubgen_interfaces(build_script_text):
    """The interfaces app/build.sh passes to StubGen, in order, as written."""
    lines = build_script_text.splitlines()
    start = next((i for i, line in enumerate(lines) if "app/gen/StubGen.java" in line), None)
    if start is None:
        raise ValueError("app/build.sh does not run app/gen/StubGen.java")
    command = []
    for line in lines[start:]:
        command.append(line.split("#", 1)[0])
        if not line.rstrip().endswith("\\"):
            break
    words = " ".join(part.rstrip().rstrip("\\") for part in command).split()
    if STUB_PACKAGE not in words:
        raise ValueError(f"StubGen is not asked to write {STUB_PACKAGE}")
    names = words[words.index(STUB_PACKAGE) + 1:]
    unexpected = [name for name in names if not JAVA_CLASS_NAME.fullmatch(name)]
    if unexpected:
        raise ValueError(f"unexpected StubGen arguments: {unexpected}")
    return names


def resolve(spelling, imports):
    """The fully qualified name of a class literal, or None when the source cannot tell."""
    first, _, rest = spelling.partition(".")
    if first[:1].islower():
        return spelling
    if first in imports:
        return imports[first] + ("." + rest if rest else "")
    return None


def stub_uses(path, text, display_path):
    code = blank_comments_and_strings(text)
    imports = {name.rsplit(".", 1)[-1]: name for name in IMPORT.findall(code)}
    uses = []
    for match in STANDIN_WRAP.finditer(code):
        spelling = re.sub(r"\s+", "", match[1])
        interface = resolve(spelling, imports)
        uses.append(StubUse(interface or spelling, interface is not None, display_path,
                            line_of(code, match.start()), "StandIn"))
    for match in DIRECT_STUB.finditer(code):
        uses.append(StubUse(match[1], False, display_path, line_of(code, match.start()),
                            "direct stub"))
    return uses


def collect_stub_uses(root):
    uses = []
    for path in sorted((root / JAVA_SOURCES).rglob("*.java")):
        text = path.read_text(encoding="utf-8")
        if "StandIn" in text or STUB_PACKAGE in text:
            uses.extend(stub_uses(path, text, path.relative_to(root)))
    return uses


def problems(uses, generated, allowlist):
    """Human-readable failures; empty when every use has its generated stub."""
    generated_set = set(generated)
    by_simple_name = {}
    for name in generated:
        by_simple_name.setdefault(name.rsplit(".", 1)[-1], []).append(name)
    found = []
    for simple, names in sorted(by_simple_name.items()):
        if len(names) > 1:
            found.append(f"StubGen list: {names} all generate {STUB_PACKAGE}.{simple}Stub")
    wrapped = set()
    for use in uses:
        if use.kind == "direct stub":
            if use.interface not in by_simple_name:
                found.append(f"{use.where()}: {STUB_PACKAGE}.{use.interface}Stub is not "
                             "generated (add its interface to the StubGen list in app/build.sh)")
            continue
        if not use.resolved:
            found.append(f"{use.where()}: cannot resolve StandIn interface {use.interface}; "
                         "import it or write its fully qualified name")
            continue
        wrapped.add(use.interface)
        if use.interface in generated_set or use.interface in allowlist:
            continue
        simple = use.interface.rsplit(".", 1)[-1]
        if simple in by_simple_name:
            found.append(f"{use.where()}: {use.interface} would get {STUB_PACKAGE}.{simple}Stub "
                         f"generated for {by_simple_name[simple]}")
        else:
            found.append(f"{use.where()}: StandIn {use.interface} has no generated stub, so "
                         "its Binder serves only its own process (add it to the StubGen list "
                         "in app/build.sh)")
    for interface in sorted(allowlist):
        if interface not in wrapped:
            found.append(f"SAME_PROCESS_ONLY: {interface} is no longer wrapped with StandIn")
        elif interface in generated_set:
            found.append(f"SAME_PROCESS_ONLY: {interface} now has a generated stub")
    return found


def status(use, generated, generated_simple_names):
    if use.kind == "direct stub":
        return "generated" if use.interface in generated_simple_names else "MISSING"
    if use.interface in generated:
        return "generated"
    return "same-process only" if use.interface in SAME_PROCESS_ONLY else "MISSING"


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--root", type=Path, default=ROOT)
    args = parser.parse_args(argv)
    root = args.root.resolve()
    generated = stubgen_interfaces((root / BUILD_SCRIPT).read_text(encoding="utf-8"))
    uses = collect_stub_uses(root)
    generated_simple_names = {name.rsplit(".", 1)[-1] for name in generated}
    for use in uses:
        print(f"{status(use, generated, generated_simple_names):17} {use.kind:11} "
              f"{use.interface}  {use.where()}")
    found = problems(uses, generated, SAME_PROCESS_ONLY)
    for problem in found:
        print("FAIL " + problem, file=sys.stderr)
    print(f"{len(uses)} stub uses, {len(generated)} generated stubs, {len(found)} problems")
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
