/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import com.gesher.server.StandIn;

/** Verified App Links resolution and domain_verification state through forced Binder parcels. */
public final class AppLinksContractTest {
    public static void main(String[] args) throws Exception {
        System.loadLibrary("android_runtime");
        try {
            int checks = com.gesher.server.AppLinksResolutionFixture.run(true);
            System.out.println("AppLinksContractTest all passed: " + checks + " checks; binder=true");
        } finally {
            StandIn.setStrict(false);
        }
    }
}
