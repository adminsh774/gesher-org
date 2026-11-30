/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.widgetapp;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;

/** Handles the update action but has no provider meta-data: no widget provider. */
public final class NotAProvider extends BroadcastReceiver {
    @Override
    public void onReceive(Context context, Intent intent) {
        Report.line("not a provider received " + intent.getAction());
    }
}
