/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.widgetapp;

import android.util.Log;

/** Lines on stdout (the app's device log), prefixed "widgetapp: ", for the tests. */
final class Report {
    private Report() {
    }

    static void line(String message) {
        System.out.println("widgetapp: " + message);
        System.out.flush();
        Log.i("widgetapp", message);
    }
}
