"""Contracts of tools/check_standin_stubs.py on small source trees and on this checkout."""
import importlib.util
from pathlib import Path
import tempfile
import textwrap
import unittest

TOOL = Path(__file__).resolve().parents[1] / "check_standin_stubs.py"
spec = importlib.util.spec_from_file_location("check_standin_stubs", TOOL)
check = importlib.util.module_from_spec(spec)
spec.loader.exec_module(check)

BUILD_SH = textwrap.dedent("""\
    gencp=x
    java -cp "$gencp" "$(native "$root/app/gen/StubGen.java")" \\
      "$(native "$work/gen")" com.gesher.server.stub \\
      android.app.IActivityManager \\
      android.media.IAudioService  # comment after an argument
    # The next command is not StubGen's.
    java -cp "$gencp" other.Main android.print.IPrintManager
    """)


def services_source(body, imports=""):
    return textwrap.dedent("""\
        package com.gesher.server;
        import android.app.IActivityManager;
        %s
        final class Services {
            void create() {
        %s
            }
        }
        """) % (imports, textwrap.indent(textwrap.dedent(body), " " * 8))


class SourceTree:
    """A temporary checkout with app/build.sh and one Java file."""

    def __init__(self, java, build_sh=BUILD_SH):
        self.dir = tempfile.TemporaryDirectory()
        self.root = Path(self.dir.name)
        (self.root / "app/java/com/gesher/server").mkdir(parents=True)
        (self.root / "app/build.sh").write_text(build_sh, encoding="utf-8")
        (self.root / "app/java/com/gesher/server/Services.java").write_text(
            java, encoding="utf-8")

    def problems(self, allowlist=None):
        generated = check.stubgen_interfaces(
            (self.root / "app/build.sh").read_text(encoding="utf-8"))
        uses = check.collect_stub_uses(self.root)
        return check.problems(uses, generated, allowlist or {})

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.dir.cleanup()


class StubGenListTests(unittest.TestCase):
    def test_reads_only_the_stubgen_command_and_strips_comments(self):
        self.assertEqual(check.stubgen_interfaces(BUILD_SH),
                         ["android.app.IActivityManager", "android.media.IAudioService"])

    def test_missing_command_or_unexpected_argument_is_an_error(self):
        with self.assertRaisesRegex(ValueError, "does not run"):
            check.stubgen_interfaces("java -cp x Other.java a.b.C\n")
        with self.assertRaisesRegex(ValueError, "unexpected StubGen arguments"):
            check.stubgen_interfaces(
                'java app/gen/StubGen.java out com.gesher.server.stub "$extra"\n')


class StubUseTests(unittest.TestCase):
    def test_listed_imported_and_qualified_interfaces_pass(self):
        java = services_source("""\
            StandIn.of(IActivityManager.class, am);
            StandIn.ofStrictDefaults(
                    android.media.IAudioService.class, audio);
            new com.gesher.server.stub.IAudioServiceStub(audio);
            """)
        with SourceTree(java) as tree:
            self.assertEqual(tree.problems(), [])

    def test_unlisted_interface_is_reported_with_its_line(self):
        java = services_source("""\
            StandIn.of(IActivityManager.class, am);
            services.put("print", StandIn.of(android.print.IPrintManager.class,
                    print).asBinder());
            """)
        with SourceTree(java) as tree:
            [problem] = tree.problems()
        self.assertIn("Services.java:7: StandIn android.print.IPrintManager has no generated "
                      "stub", problem)

    def test_imported_unlisted_interface_is_resolved_and_reported(self):
        java = services_source("StandIn.of(IPrintManager.class, print);",
                               imports="import android.print.IPrintManager;")
        with SourceTree(java) as tree:
            [problem] = tree.problems()
        self.assertIn("android.print.IPrintManager", problem)

    def test_comments_and_strings_are_not_uses(self):
        java = services_source("""\
            // StandIn.of(android.print.IPrintManager.class, print);
            /* new com.gesher.server.stub.IPrintManagerStub(print); */
            String s = "StandIn.of(android.print.IPrintManager.class, x)";
            """)
        with SourceTree(java) as tree:
            self.assertEqual(tree.problems(), [])

    def test_unresolvable_class_literal_fails_instead_of_passing(self):
        java = services_source("StandIn.of(IPrintManager.class, print);",
                               imports="import android.print.*;")
        with SourceTree(java) as tree:
            [problem] = tree.problems()
        self.assertIn("cannot resolve StandIn interface IPrintManager", problem)

    def test_direct_stub_without_a_listed_interface_is_reported(self):
        java = services_source("new com.gesher.server.stub.IBatteryStatsStub(stats);")
        with SourceTree(java) as tree:
            [problem] = tree.problems()
        self.assertIn("com.gesher.server.stub.IBatteryStatsStub is not generated", problem)

    def test_simple_name_collision_is_reported(self):
        build_sh = BUILD_SH.replace("android.media.IAudioService",
                                    "android.media.IAudioService other.IActivityManager")
        java = services_source("StandIn.of(other.IAudioService.class, x);")
        with SourceTree(java, build_sh) as tree:
            found = tree.problems()
        self.assertTrue(any("all generate com.gesher.server.stub.IActivityManagerStub" in p
                            for p in found), found)
        self.assertTrue(any("other.IAudioService would get com.gesher.server.stub."
                            "IAudioServiceStub" in p for p in found), found)


class AllowlistTests(unittest.TestCase):
    def test_same_process_interface_passes_only_while_it_is_still_unlisted(self):
        java = services_source("StandIn.of(android.os.IServiceManager.class, sm);")
        allow = {"android.os.IServiceManager": "single process"}
        with SourceTree(java) as tree:
            self.assertEqual(tree.problems(allow), [])
        listed = BUILD_SH.replace("android.media.IAudioService",
                                  "android.media.IAudioService android.os.IServiceManager")
        with SourceTree(java, listed) as tree:
            self.assertEqual(tree.problems(allow),
                             ["SAME_PROCESS_ONLY: android.os.IServiceManager now has a "
                              "generated stub"])

    def test_stale_allowlist_entry_is_reported(self):
        java = services_source("StandIn.of(IActivityManager.class, am);")
        with SourceTree(java) as tree:
            self.assertEqual(tree.problems({"android.os.IServiceManager": "gone"}),
                             ["SAME_PROCESS_ONLY: android.os.IServiceManager is no longer "
                              "wrapped with StandIn"])

    def test_every_allowlist_entry_gives_a_reason(self):
        for interface, reason in check.SAME_PROCESS_ONLY.items():
            with self.subTest(interface=interface):
                self.assertTrue(reason.strip())


class CheckoutTests(unittest.TestCase):
    def test_this_checkout_has_a_stub_for_every_cross_process_standin(self):
        generated = check.stubgen_interfaces(
            (check.ROOT / check.BUILD_SCRIPT).read_text(encoding="utf-8"))
        uses = check.collect_stub_uses(check.ROOT)
        self.assertIn("android.app.IActivityManager", {use.interface for use in uses})
        self.assertEqual(check.problems(uses, generated, check.SAME_PROCESS_ONLY), [])


if __name__ == "__main__":
    unittest.main()
