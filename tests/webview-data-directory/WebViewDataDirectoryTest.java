/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.app.webview;

import java.util.HashMap;
import java.util.Locale;
import java.util.Map;

/** Android's suffix names kept where Windows can hold them; distinct escaped names otherwise. */
public final class WebViewDataDirectoryTest {
    static int checks;
    static final String P = "app_webview";
    static final String COLON = String.valueOf((char) 0xF03A);   // gesher-base's ':' on disk
    static final String PRIVATE = String.valueOf((char) 0xF041); // not a reserved character's code

    static void check(boolean value, String label) {
        if (!value) throw new AssertionError(label);
        checks++;
    }

    static String repeat(char c, int n) {
        return new String(new char[n]).replace('\0', c);
    }

    static void kept(String suffix) {
        check(WebViewDataDirectory.keepsAndroidName(P, suffix), "kept: " + suffix);
        check(WebViewDataDirectory.select(P, suffix, null).equals(P + "_" + suffix), "Android name: " + suffix);
    }

    static void escaped(String suffix) {
        check(!WebViewDataDirectory.keepsAndroidName(P, suffix), "escaped: " + suffix);
        String name = WebViewDataDirectory.select(P, suffix, null);
        check(name.startsWith(P + "_%"), "escaped name: " + name);
        check(name.length() <= P.length() + 3 + WebViewDataDirectory.MAX_ESCAPED, "escaped length: " + name);
        windowsSafe(name);
    }

    /** One NTFS name that Windows does not alter: no reserved character, separator or trailing dot/space. */
    static void windowsSafe(String name) {
        check(name.length() <= 255, "length " + name.length());
        for (char c : name.toCharArray()) {
            check(c >= 0x20 && c < 0x7f && "<>:\"/\\|?*".indexOf(c) < 0, "Windows-safe character in " + name);
        }
        char last = name.charAt(name.length() - 1);
        check(last != '.' && last != ' ', "no trailing dot or space: " + name);
        String stem = name.contains(".") ? name.substring(0, name.indexOf('.')) : name;
        check(!stem.matches("(?i)(CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9])"), "not a device name: " + name);
    }

    public static void main(String[] args) {
        check(P.equals(WebViewDataDirectory.select(P, null, null)), "no suffix");
        // SmartThings' :Core process passes its process name.
        kept("com.samsung.android.oneconnect:Core");
        kept("");
        kept("fixtureA");
        kept("a<b>c\"d|e?f*g");
        kept("tab\tcontrol" + (char) 1);
        kept("CON");
        kept("NUL.txt");
        kept("com1");
        kept("..x");
        kept("\u05e2\u05d1\u05e8\u05d9\u05ea");
        kept("emoji\ud83d\ude00");
        kept("50%");
        // gesher-base decodes only U+F000 + a reserved character; others are ordinary names.
        kept("private" + PRIVATE + "use");
        kept("nul" + (char) 0xF000 + "code");
        kept("slash" + (char) 0xF02F + "code");
        kept(repeat('x', WebViewDataDirectory.MAX_KEPT_NAME - P.length() - 1));

        escaped(".");
        escaped("trailing.");
        escaped("..");
        escaped("trailing ");
        escaped("back\\slash");
        escaped("x\\..\\escape");
        escaped("nul\0char");
        escaped("%leading");
        escaped("private" + COLON + "use");
        escaped("control" + (char) 0xF001);
        escaped("lone\ud83d");
        escaped("lone\ude00x");
        escaped(repeat('x', WebViewDataDirectory.MAX_KEPT_NAME - P.length()));
        escaped(repeat('x', 244));
        escaped(repeat('X', 400));

        check(WebViewDataDirectory.escapedName(P, "Core.").equals(P + "_%%0043ore%002E"), "escaped form");
        check(WebViewDataDirectory.escapedName(P, "a.b").equals(P + "_%a.b"), "inner dot kept");
        check(WebViewDataDirectory.escapedName(P, "trailing\\dot.").equals(P + "_%trailing%005Cdot%002E"),
                "backslash and trailing dot escaped");
        check(WebViewDataDirectory.escapedName(P, repeat('y', 64)).equals(P + "_%" + repeat('y', 64)),
                "escaped part at the limit kept");
        String hashed = WebViewDataDirectory.escapedName(P, repeat('y', 65));
        check(hashed.matches(P + "_%#[0-9a-f]{64}"), "long names hashed: " + hashed);
        check(WebViewDataDirectory.escapedName(P, repeat('Y', 13)).matches(P + "_%#[0-9a-f]{64}"),
                "escaped part over the limit hashed");

        // Case: NTFS opens an existing case variant, so the second spelling gets its own name.
        String[] listing = {"app_webview_fixtureA", "cache"};
        check(WebViewDataDirectory.select(P, "fixtureA", listing).equals("app_webview_fixtureA"), "own directory reused");
        String alias = WebViewDataDirectory.select(P, "FIXTUREa", listing);
        check(alias.equals(WebViewDataDirectory.escapedName(P, "FIXTUREa")), "case alias escaped: " + alias);
        check(!alias.equalsIgnoreCase("app_webview_fixtureA"), "case alias distinct");
        check(WebViewDataDirectory.select(P, "FIXTUREa", new String[]{"app_webview_fixtureA", "app_webview_FIXTUREa"})
                .equals("app_webview_FIXTUREa"), "case-sensitive directory keeps both");
        check(WebViewDataDirectory.select(P, "other", listing).equals("app_webview_other"), "unrelated name kept");
        // The listing gives encoded characters decoded, as gesher-base's readdir does.
        check(WebViewDataDirectory.select(P, "a:B", new String[]{"app_webview_a:b"})
                .equals(WebViewDataDirectory.escapedName(P, "a:B")), "case alias of a decoded name");
        check(WebViewDataDirectory.select(P, "a:b", new String[]{"app_webview_a:b"}).equals("app_webview_a:b"),
                "decoded name is its own");

        // Only long profiles an earlier Gesher created under Android's name are used again:
        // this code never creates a name that long, so no other suffix can own it.
        String legacyLong = repeat('l', 200);
        String[] legacy = {"app_webview_%legacy", "app_webview_x:y", "app_webview_" + legacyLong};
        check(WebViewDataDirectory.select(P, legacyLong, legacy).equals("app_webview_" + legacyLong), "legacy long name");
        check(WebViewDataDirectory.select(P, repeat('L', 200), legacy)
                .equals(WebViewDataDirectory.escapedName(P, repeat('L', 200))), "a legacy profile's case variant is not reused");
        check(WebViewDataDirectory.select(P, "%legacy", legacy).equals(WebViewDataDirectory.escapedName(P, "%legacy")),
                "leading % is not reused: it is the escaped names' namespace");
        check(WebViewDataDirectory.select(P, "x" + COLON + "y", legacy)
                .equals(WebViewDataDirectory.escapedName(P, "x" + COLON + "y")),
                "U+F000 + a reserved character is not reused: it is the reserved spelling's directory");
        check(WebViewDataDirectory.select(P, "%" + legacyLong, new String[]{"app_webview_%" + legacyLong})
                .equals(WebViewDataDirectory.escapedName(P, "%" + legacyLong)), "long leading % is not reused");
        check(WebViewDataDirectory.select(P, "dot.", new String[]{"app_webview_dot."})
                .equals(WebViewDataDirectory.escapedName(P, "dot.")), "never accepted before: escaped");
        check(!WebViewDataDirectory.legacyAccepted("a:b") && !WebViewDataDirectory.legacyAccepted("a\\b")
                && WebViewDataDirectory.legacyAccepted("%x") && !WebViewDataDirectory.legacyAccepted(repeat('z', 244)),
                "the old acceptance rule");
        check(WebViewDataDirectory.legacyReusable(P, legacyLong) && !WebViewDataDirectory.legacyReusable(P, "%legacy")
                && !WebViewDataDirectory.legacyReusable(P, repeat('l', 116)) && WebViewDataDirectory.legacyReusable(P, repeat('l', 117))
                && !WebViewDataDirectory.legacyReusable(P, repeat('l', 244)), "reusable legacy names");
        check(WebViewDataDirectory.decodeReserved("a" + COLON + PRIVATE).equals("a:" + PRIVATE), "decode");

        // Escaped names differ from each other ignoring case, and from every kept Android name.
        String[] suffixes = {"Core", "core", "CORE", "core.", "core ", "core%", "%core", "%%core", "%0063ore",
                "%0043ore", "%#x", "a\\b", "a%005Cb", "a:b", "a" + COLON + "b", "trailing.", "trailing%002E", "",
                ".", "..", "x\0", "x\ud800", "x\udc00", "\ud800\udc00", repeat('z', 244), repeat('Z', 244),
                repeat('q', 300), repeat('q', 301), repeat('y', 64), repeat('y', 65)};
        Map<String, String> escapedNames = new HashMap<>();
        for (String suffix : suffixes) {
            String owner = escapedNames.putIfAbsent(
                    WebViewDataDirectory.escapedName(P, suffix).toUpperCase(Locale.ROOT), suffix);
            check(owner == null, "escaped collision: " + suffix + " / " + owner);
        }
        for (String suffix : suffixes) {
            if (!WebViewDataDirectory.keepsAndroidName(P, suffix)) continue;
            String owner = escapedNames.get(WebViewDataDirectory.androidName(P, suffix).toUpperCase(Locale.ROOT));
            check(owner == null, "kept name in the escaped namespace: " + suffix + " / " + owner);
        }
        // Names this code creates are never longer than MAX_KEPT_NAME; reused legacy names
        // always are, so a reused directory cannot be one this code made for another suffix.
        for (String suffix : suffixes) {
            check(WebViewDataDirectory.select(P, suffix, null).length() <= WebViewDataDirectory.MAX_KEPT_NAME,
                    "created name length: " + suffix);
            check(WebViewDataDirectory.escapedName(P, suffix).length() <= WebViewDataDirectory.MAX_KEPT_NAME,
                    "escaped name length: " + suffix);
        }

        // Processes choosing their directories one after another on one case-folding disk:
        // distinct suffixes never share one, whatever was there before (QA's probe cases too).
        String hashedY = WebViewDataDirectory.escapedName(P, repeat('y', 65));
        String[][] sequences = {
            {"trailing.", "%trailing%002E"},
            {"FOO", "foo", "%foo"},
            {repeat('y', 65), "%#" + hashedY.substring(hashedY.indexOf('#') + 1)},
            {"a:b", "a" + COLON + "b"},
            {"a" + COLON + "b", "a:b"},
            {"%foo", "FOO", "foo"},
            {"Core", "core", "CORE", "%core", "%%0063ore", "core.", "%core%002E"},
            {legacyLong, repeat('L', 200), "%" + legacyLong},
        };
        String[][] seeds = {{}, legacy, {"app_webview_FOO", "app_webview_a:b", "app_webview_" + repeat('L', 200)}};
        for (String[] seed : seeds) {
            for (String[] sequence : sequences) {
                simulate(seed, sequence);
                String[] reversed = sequence.clone();
                java.util.Collections.reverse(java.util.Arrays.asList(reversed));
                simulate(seed, reversed);
            }
            simulate(seed, suffixes);
            String[] all = suffixes.clone();
            java.util.Collections.reverse(java.util.Arrays.asList(all));
            simulate(seed, all);
        }

        // Stable: the same suffix always gives the same name.
        check(WebViewDataDirectory.escapedName(P, "x:Y").equals(WebViewDataDirectory.escapedName(P, "x:Y")), "stable");
        System.out.println("WebViewDataDirectoryTest all passed: " + checks + " checks");
    }

    /**
     * Each suffix picks its directory from the listing, as GesherWebView does, and the disk
     * then holds it (decoded, folded as NTFS folds case). Seeded directories belong to the
     * suffix an earlier Gesher kept under Android's name (or to nobody we test).
     */
    static void simulate(String[] seed, String[] sequence) {
        Map<String, String> owners = new HashMap<>();
        java.util.List<String> listing = new java.util.ArrayList<>();
        for (String name : seed) {
            listing.add(name);
            owners.put(name.toUpperCase(Locale.ROOT), "seed:" + name.substring(P.length() + 1));
        }
        for (String suffix : sequence) {
            String name = WebViewDataDirectory.select(P, suffix, listing.toArray(new String[0]));
            String disk = WebViewDataDirectory.decodeReserved(name);
            String key = disk.toUpperCase(Locale.ROOT);
            String owner = owners.get(key);
            if (owner == null) {
                owners.put(key, suffix);
                listing.add(disk);
            } else {
                // Only the suffix whose name the existing directory has exactly may use it.
                check(owner.equals(suffix) || owner.equals("seed:" + suffix),
                        "shared directory " + disk + ": " + suffix + " / " + owner);
            }
        }
    }
}
