/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.lifeapp;

import android.content.Intent;
import android.graphics.Color;
import android.os.Bundle;
import android.view.Gravity;
import android.view.View;
import android.widget.FrameLayout;

/**
 * An Activity with a translucent theme (Theme.Translucent: windowIsTranslucent, a
 * transparent background): a blue square in the middle of a transparent window. The
 * Activity below it stays visible, paused, not stopped. Clicking the square starts
 * OpaqueActivity over it, which stops both (as a sign-in screen with a translucent theme
 * opening an opaque challenge page).
 */
public class TranslucentActivity extends Reporting {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        FrameLayout root = new FrameLayout(this);
        View blue = new View(this);
        blue.setBackgroundColor(Color.BLUE);
        blue.setOnClickListener(v -> startActivity(new Intent(this, OpaqueActivity.class)));
        int size = Math.round(80 * getResources().getDisplayMetrics().density);
        root.addView(blue, new FrameLayout.LayoutParams(size, size, Gravity.CENTER));
        setContentView(root);
        blue.post(() -> say("TranslucentActivity blue at " + center(blue)));
    }
}
