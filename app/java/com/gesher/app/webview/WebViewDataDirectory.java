package com.gesher.app.webview;

import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;

/**
 * The name of a process's WebView data directory (docs/webview.md).
 *
 * <p>Android's WebView keeps its data in {@code app_webview} or, after
 * {@code WebView.setDataDirectorySuffix(suffix)}, in {@code app_webview_<suffix>}. Android
 * accepts every suffix without a '/' (SmartThings passes its process name,
 * {@code com.samsung.android.oneconnect:Core}). Gesher keeps that name whenever Windows can
 * store it as its own directory: gesher-base stores the characters Windows reserves
 * ({@code < > : " | ? *}, 1-31) as private-use characters and gives them back to Linux code
 * (ADR 0083), so the app lists and opens the name it chose.
 *
 * <p>A few names cannot be stored that way: '\' separates names on Windows, a NUL is not a
 * file name character, a trailing dot or space is dropped by Windows, a private-use
 * character that gesher-base reads back as a reserved one (U+F000 + c) or an unpaired
 * surrogate aliases another name, and a name longer than {@link #MAX_KEPT_NAME} would push
 * WebView2's profile files (EBWebView\Default\...) toward Windows' path limits. NTFS also
 * folds case, so {@code Core} and {@code core} would share a directory. Those suffixes get
 * an escaped name instead, in a separate namespace that no kept name can reach:
 * {@code app_webview_%} followed by the suffix with every character except a-z, 0-9, '-',
 * '_' and a non-final '.' written as {@code %XXXX} (its UTF-16 unit in upper-case hex).
 * Distinct suffixes give distinct escaped names even when case is ignored; an escaped part
 * longer than {@link #MAX_ESCAPED} becomes {@code app_webview_%#<SHA-256 of the suffix>}.
 * Device names (CON, NUL, COM1) cannot occur: every name starts with the
 * {@code app_webview} prefix.
 *
 * <p>The choice depends on the parent's contents, not only on the suffix: a case variant
 * of an existing profile is escaped, so whichever spelling came first keeps Android's
 * name, and a long suffix an earlier Gesher kept under Android's name keeps that profile
 * ({@link #select}).
 */
final class WebViewDataDirectory {
    /** The longest Android name kept, in UTF-16 units (NTFS allows 255 per name). */
    static final int MAX_KEPT_NAME = 128;
    /** The longest escaped part before it is hashed (a hashed name is 64 hex digits). */
    static final int MAX_ESCAPED = 64;
    private static final String HEX = "0123456789ABCDEF";

    private WebViewDataDirectory() {
    }

    /** Android's name: prefix, or prefix_suffix. */
    static String androidName(String prefix, String suffix) {
        return suffix == null ? prefix : prefix + "_" + suffix;
    }

    /** Whether gesher-base stores Android's name as itself, in a directory of its own. */
    static boolean keepsAndroidName(String prefix, String suffix) {
        if (suffix == null) return true;
        return androidName(prefix, suffix).length() <= MAX_KEPT_NAME && storable(suffix);
    }

    /** Whether gesher-base stores the suffix as itself, apart from other names, at any length. */
    private static boolean storable(String suffix) {
        if (suffix.startsWith("%")) return false; // the escaped names' namespace
        if (!suffix.isEmpty()) {
            char last = suffix.charAt(suffix.length() - 1);
            if (last == '.' || last == ' ') return false;
        }
        for (int i = 0; i < suffix.length(); i++) {
            char c = suffix.charAt(i);
            if (c == 0 || c == '\\' || c == '/') return false;
            if (encodedReserved(c)) return false;
            if (Character.isHighSurrogate(c)) {
                if (i + 1 < suffix.length() && Character.isLowSurrogate(suffix.charAt(i + 1))) {
                    i++;
                    continue;
                }
                return false;
            }
            if (Character.isLowSurrogate(c)) return false;
        }
        return true;
    }

    /** The escaped name: distinct for distinct suffixes, also when case is ignored. */
    static String escapedName(String prefix, String suffix) {
        StringBuilder sb = new StringBuilder(prefix.length() + 2 + suffix.length() * 5);
        sb.append(prefix).append("_%");
        for (int i = 0; i < suffix.length(); i++) {
            char c = suffix.charAt(i);
            boolean last = i == suffix.length() - 1;
            if (c >= 'a' && c <= 'z' || c >= '0' && c <= '9' || c == '-' || c == '_'
                    || c == '.' && !last) {
                sb.append(c);
            } else {
                sb.append('%');
                for (int shift = 12; shift >= 0; shift -= 4) sb.append(HEX.charAt((c >> shift) & 0xF));
            }
        }
        if (sb.length() - prefix.length() - 2 <= MAX_ESCAPED) return sb.toString();
        return prefix + "_%#" + sha256(suffix);
    }

    /**
     * The name to use ({@code existing} is the parent's listing, as gesher-base gives it, or
     * null): Android's when gesher-base keeps it and no other directory in the parent has it
     * under a different case; Android's for a long suffix an earlier Gesher accepted, when its
     * profile exists under exactly that name; otherwise the escaped name.
     *
     * <p>Only long names are reused: this code never creates a name longer than
     * {@link #MAX_KEPT_NAME} (kept names stop there, escaped and hashed names are shorter), so
     * such a directory can only be an earlier Gesher's, and that Gesher refused a second
     * spelling that differed only in case. Other suffixes it accepted and this code escapes
     * (a leading '%', U+F000 + a reserved character, an unpaired surrogate) share their names
     * with escaped names or with reserved-character spellings, so their old profiles are not
     * reused.
     */
    static String select(String prefix, String suffix, String[] existing) {
        String name = androidName(prefix, suffix);
        if (suffix == null) return name;
        if (keepsAndroidName(prefix, suffix)) {
            return foldedOnly(name, existing) ? escapedName(prefix, suffix) : name;
        }
        if (legacyReusable(prefix, suffix) && listed(name, existing)) return name;
        return escapedName(prefix, suffix);
    }

    /** Whether the listing has the name exactly (it lists encoded characters decoded). */
    static boolean listed(String name, String[] existing) {
        if (existing == null) return false;
        String decoded = decodeReserved(name);
        for (String other : existing) {
            if (other.equals(decoded)) return true;
        }
        return false;
    }

    /** Whether the listing has name under another case only (NTFS would open that one). */
    static boolean foldedOnly(String name, String[] existing) {
        if (existing == null) return false;
        String decoded = decodeReserved(name);
        boolean folded = false;
        for (String other : existing) {
            if (other.equals(decoded)) return false;
            if (other.length() == decoded.length() && other.equalsIgnoreCase(decoded)) folded = true;
        }
        return folded;
    }

    /** A suffix whose old profile, under Android's name, no current name can reach. */
    static boolean legacyReusable(String prefix, String suffix) {
        return androidName(prefix, suffix).length() > MAX_KEPT_NAME && legacyAccepted(suffix)
                && storable(suffix);
    }

    /** The suffixes Gesher accepted before it took Android's rule (patch 0782's old check). */
    static boolean legacyAccepted(String suffix) {
        if (suffix.length() > 243 || suffix.equals(".") || suffix.equals("..")
                || suffix.endsWith(".") || suffix.endsWith(" ")) {
            return false;
        }
        for (int i = 0; i < suffix.length(); i++) {
            char c = suffix.charAt(i);
            if (c < 32 || "<>:\"/\\|?*".indexOf(c) >= 0) return false;
        }
        return true;
    }

    /** gesher-base's reserved characters (ADR 0083): 1-31 and {@code : * ? " < > |}. */
    private static boolean reserved(char c) {
        return c >= 1 && c < 0x20 || ":*?\"<>|".indexOf(c) >= 0;
    }

    /** A character gesher-base reads back from disk as a reserved one (U+F000 + c). */
    static boolean encodedReserved(char c) {
        return c >= 0xF000 && c < 0xF080 && reserved((char) (c - 0xF000));
    }

    /** The name as gesher-base lists it: U+F000 + a reserved character comes back as c. */
    static String decodeReserved(String name) {
        StringBuilder sb = new StringBuilder(name.length());
        for (int i = 0; i < name.length(); i++) {
            char c = name.charAt(i);
            sb.append(encodedReserved(c) ? (char) (c - 0xF000) : c);
        }
        return sb.toString();
    }

    private static String sha256(String value) {
        try {
            // Each UTF-16 unit as is: a charset would replace an unpaired surrogate.
            byte[] units = new byte[value.length() * 2];
            for (int i = 0; i < value.length(); i++) {
                units[2 * i] = (byte) (value.charAt(i) >> 8);
                units[2 * i + 1] = (byte) value.charAt(i);
            }
            byte[] digest = MessageDigest.getInstance("SHA-256").digest(units);
            StringBuilder sb = new StringBuilder(digest.length * 2);
            for (byte b : digest) sb.append(HEX.charAt((b >> 4) & 0xF)).append(HEX.charAt(b & 0xF));
            return sb.toString().toLowerCase(java.util.Locale.ROOT);
        } catch (NoSuchAlgorithmException e) {
            throw new IllegalStateException(e);
        }
    }
}
