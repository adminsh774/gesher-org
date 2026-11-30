// dalvikvm runs this with the path of art_lsplant_test.so (tests/native/
// art_lsplant_test.cc): ART's own dispatch through the ART symbol layer
// (ADR 0098, patches/art/0805, compat/art/art_symbol_layer.cc). The library
// finds the stand-in libart.so as an ART-hooking framework does and hooks
// Class::SetStatus, ClassLinker::RegisterNative and UnregisterNative Dobby's
// way; then this class makes ART call them: a class initialized, a native
// registered (then called) and unregistered. Each hook must see ART's
// arguments and its backup must reach ART's own body (the class is initialized,
// the native works). Prints "ArtLayerDispatchTest all passed" and exits 0.
package gesher;

public class ArtLayerDispatchTest {
    static int failures;

    static void check(String what, boolean ok) {
        System.out.println("  " + what + ": " + (ok ? "ok" : "FAIL"));
        if (!ok) failures++;
    }

    // Java_gesher_ArtLayerDispatchTest_*, in art_lsplant_test.so.
    static native int find();
    static native int hook(int which);
    static native int hookCalls(int hook);
    static native long hookArg(int hook, int n);
    static native long statusMask();
    static native boolean registerAdd(Class<?> c);
    static native boolean unregister(Class<?> c);
    static native int registerDelta();
    static native boolean registerMethod();

    // Registered by registerAdd (RegisterNatives), not found by name.
    static native int registeredAdd(int a, int b);

    // Initialized only by the test, after the hooks are in place.
    static class Fresh {
        static int value = 41 + 1;
    }

    public static void main(String[] args) {
        System.load(args[0]);
        check("libart.so found in /proc/self/maps and parsed as LSPlant's ElfImg does",
                find() == 0);
        // SetStatus (0), RegisterNative (1), UnregisterNative (2).
        int hooked = hook(0x7);
        check("SetStatus, RegisterNative and UnregisterNative hooked Dobby's way (" + hooked + ")",
                hooked == 0);

        int before = hookCalls(0);
        int value = 0;
        try {
            value = Class.forName("gesher.ArtLayerDispatchTest$Fresh").getDeclaredField("value")
                    .getInt(null);
        } catch (ReflectiveOperationException e) {
            e.printStackTrace();
        }
        check("ART's Class::SetStatus reaches the hook while a class loads", hookCalls(0) > before);
        check("the hook saw the class reach kInitialized (15)",
                (statusMask() & (1L << 15)) != 0);
        check("the backup reached ART's body: the class is initialized (" + value + ")",
                value == 42);

        // (ART links a native found by name through RegisterNative too, the first
        // time it is called: the count is taken inside registerAdd.)
        boolean registered = registerAdd(ArtLayerDispatchTest.class);
        check("RegisterNatives through the layer", registered);
        check("ART's ClassLinker::RegisterNative reaches the hook once (" + registerDelta() + ")",
                registerDelta() == 1);
        check("the hook gets the ArtMethod being registered", registerMethod());
        check("the hook gets the native code", hookArg(1, 3) != 0);
        int sum = 0;
        try {
            sum = registeredAdd(20, 22);
        } catch (UnsatisfiedLinkError e) {
            e.printStackTrace();
        }
        check("the backup reached ART's body: the registered native runs (" + sum + ")", sum == 42);

        int unregisters = hookCalls(2);
        check("UnregisterNatives through the layer", unregister(ArtLayerDispatchTest.class));
        check("ART's ClassLinker::UnregisterNative reaches the hook ("
                + (hookCalls(2) - unregisters) + ")", hookCalls(2) > unregisters);
        boolean unlinked = false;
        try {
            registeredAdd(1, 2);
        } catch (UnsatisfiedLinkError e) {
            unlinked = true;
        }
        check("the backup reached ART's body: the native is unregistered", unlinked);

        System.out.println(failures == 0 ? "ArtLayerDispatchTest all passed"
                : "ArtLayerDispatchTest: " + failures + " failed");
        System.exit(failures == 0 ? 0 : 1);
    }
}
