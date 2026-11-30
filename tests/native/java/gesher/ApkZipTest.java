// dalvikvm runs this with the path of apk_zip_lib.so (tests/native/apk_zip_lib.c)
// and a writable directory: it stores the library in APKs it writes (a STORED
// entry at a 4096-aligned offset, as zipalign -p leaves lib/<abi>/*.so, and a
// DEFLATED one) and System.load()s "<apk>!/<entry>", as LSPatch loads
// base.apk!/assets/lspatch/so/<abi>/liblspatch.so (issue #695). That goes
// through ART's host libnativeloader path to gesher-base's dlopen and the JNI
// bridge's ElfOpen (compat/bionic/jni_bridge.cc), which opens it as bionic's
// linker does (compat/bionic/zip_library.cc).
// Prints "ApkZipTest all passed" and exits 0 when every check passes.
package gesher;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.FilterOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.zip.CRC32;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

public class ApkZipTest {
    static int failures;
    static final String ENTRY = "assets/lspatch/so/x86_64/libapkzip.so";

    static void check(String what, boolean ok, String detail) {
        System.out.println("  " + what + ": " + (ok ? "ok" : "FAIL (" + detail + ")"));
        if (!ok) failures++;
    }

    static byte[] read(File file) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        try (InputStream in = new FileInputStream(file)) {
            byte[] buffer = new byte[65536];
            int n;
            while ((n = in.read(buffer)) > 0) out.write(buffer, 0, n);
        }
        return out.toByteArray();
    }

    // Counts what reaches the file, for the offset of the next local header.
    static final class Counting extends FilterOutputStream {
        long count;
        Counting(OutputStream out) { super(out); }
        @Override public void write(int b) throws IOException { out.write(b); count++; }
        @Override public void write(byte[] b, int off, int len) throws IOException {
            out.write(b, off, len);
            count += len;
        }
    }

    // An APK with a small manifest first, then the library: STORED with an
    // extra field that puts its data at a multiple of 4096 (what zipalign -p
    // does), or DEFLATED.
    static void writeApk(File apk, byte[] library, boolean stored) throws IOException {
        Counting counting = new Counting(new FileOutputStream(apk));
        try (ZipOutputStream zip = new ZipOutputStream(counting)) {
            zip.putNextEntry(new ZipEntry("AndroidManifest.xml"));
            zip.write("<manifest package=\"com.gesher.apkzip\"/>\n".getBytes("UTF-8"));
            zip.closeEntry();
            zip.flush();
            ZipEntry entry = new ZipEntry(ENTRY);
            if (stored) {
                CRC32 crc = new CRC32();
                crc.update(library);
                entry.setMethod(ZipEntry.STORED);
                entry.setSize(library.length);
                entry.setCompressedSize(library.length);
                entry.setCrc(crc.getValue());
                // Local header: 30 bytes + name + extra (one 4-byte header + padding).
                long data = counting.count + 30 + ENTRY.length() + 4;
                int padding = (int) ((4096 - data % 4096) % 4096);
                byte[] extra = new byte[4 + padding];
                extra[0] = (byte) 0x35;  // 0xd935: zipalign's alignment field
                extra[1] = (byte) 0xd9;
                extra[2] = (byte) padding;
                extra[3] = (byte) (padding >> 8);
                entry.setExtra(extra);
            }
            zip.putNextEntry(entry);
            zip.write(library);
            zip.closeEntry();
        }
    }

    static String load(String path) {
        try {
            System.load(path);
            return null;
        } catch (UnsatisfiedLinkError e) {
            return String.valueOf(e.getMessage());
        }
    }

    public static void main(String[] args) throws Exception {
        byte[] library = read(new File(args[0]));
        File dir = new File(args[1], "apk-zip-java");
        dir.mkdirs();
        File good = new File(dir, "base.apk");
        File deflated = new File(dir, "deflated.apk");
        writeApk(good, library, true);
        writeApk(deflated, library, false);

        String path = good.getPath() + "!/" + ENTRY;
        String error = load(path);
        check("System.load of base.apk!/" + ENTRY + " loads the stored library", error == null,
                error);
        error = load(path);
        check("a second System.load of it succeeds", error == null, error);
        String bad = deflated.getPath() + "!/" + ENTRY;
        error = load(bad);
        check("System.load of a DEFLATED entry fails with bionic's text",
                ("dlopen failed: library \"" + bad + "\" not found").equals(error), error);
        String missing = good.getPath() + "!/assets/lspatch/so/x86_64/libmissing.so";
        error = load(missing);
        check("System.load of a missing entry fails with bionic's text",
                ("dlopen failed: library \"" + missing + "\" not found").equals(error), error);

        // The APK stays mapped (the library is never unloaded); the rest goes.
        deflated.delete();
        if (failures == 0) System.out.println("ApkZipTest all passed");
        System.exit(failures == 0 ? 0 : 1);
    }
}
