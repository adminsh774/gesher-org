/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import android.net.nsd.NsdManager;
import android.net.nsd.NsdServiceInfo;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;

/**
 * Separate registering process for NsdLoopbackWindowsTest: registers an owned
 * service through the production NsdManager (Windows DnsServiceRegister), then
 * unregisters when asked ("unregister"), exits without unregistering ("exit"), or
 * waits to be terminated by the test track ("die").
 */
public final class NsdRegistrarFixture {
    public static void main(String[] args) throws Exception {
        if (args.length != 5) throw new IllegalArgumentException("type name port control mode");
        String type = args[0], name = args[1], mode = args[4];
        int port = Integer.parseInt(args[2]);
        Path control = Path.of(args[3]);
        if (!type.startsWith("_gr")) throw new IllegalArgumentException("Owned fixture type required");
        System.loadLibrary("android_runtime");
        NsdManager manager = new NsdManager(null);
        NsdServiceInfo info = new NsdServiceInfo();
        info.setServiceName(name);
        info.setServiceType(type);
        info.setPort(port);
        info.setAttribute("text", "שלום=1");
        info.setAttribute("flag", (String) null);
        NsdManager.RegistrationListener listener = new NsdManager.RegistrationListener() {
            public void onRegistrationFailed(NsdServiceInfo value, int error) { write(control, "failed-" + mode, "" + error); }
            public void onUnregistrationFailed(NsdServiceInfo value, int error) { write(control, "unregfailed-" + mode, "" + error); }
            public void onServiceRegistered(NsdServiceInfo value) { write(control, "registered-" + mode, value.getServiceName()); }
            public void onServiceUnregistered(NsdServiceInfo value) { write(control, "unregistered-" + mode, value.getServiceName()); }
        };
        manager.registerService(info, NsdManager.PROTOCOL_DNS_SD, Runnable::run, listener);
        long deadline = System.currentTimeMillis() + 170_000;
        while (System.currentTimeMillis() < deadline) {
            // "die": the test track terminates this process (TerminateProcess, as Gesher's
            // force-stop and uninstall do); it never unregisters by itself.
            if (mode.equals("exit") && Files.exists(control.resolve("exit"))) {
                // The process ends normally without unregistering.
                System.exit(0);
            }
            if (mode.equals("unregister") && Files.exists(control.resolve("stop-" + mode))) {
                manager.unregisterService(listener);
                while (!Files.exists(control.resolve("unregistered-" + mode))
                        && !Files.exists(control.resolve("unregfailed-" + mode))) Thread.sleep(20);
                return;
            }
            Thread.sleep(20);
        }
    }

    static void write(Path control, String file, String text) {
        try {
            Path temporary = control.resolve(file + ".new");
            Files.write(temporary, text.getBytes(StandardCharsets.UTF_8));
            Files.move(temporary, control.resolve(file));
        } catch (Exception error) {
            throw new RuntimeException(error);
        }
    }
}
