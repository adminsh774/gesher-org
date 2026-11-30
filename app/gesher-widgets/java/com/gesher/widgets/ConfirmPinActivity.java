/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.widgets;

import android.app.Activity;
import android.appwidget.AppWidgetManager;
import android.appwidget.AppWidgetProviderInfo;
import android.content.Intent;
import android.content.pm.LauncherApps;
import android.content.pm.PackageManager;
import android.os.Bundle;
import android.util.TypedValue;
import android.view.Gravity;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

/**
 * LauncherApps.ACTION_CONFIRM_PIN_APPWIDGET, which the system server sends for an app's
 * AppWidgetManager.requestPinAppWidget: the user adds the widget to Gesher Widgets or
 * declines. On Add the widget is bound to this host and the request is accepted with its
 * id, which sends the app's success callback; a declined request sends nothing, as on
 * Android.
 */
public final class ConfirmPinActivity extends Activity {
    private LauncherApps.PinItemRequest mRequest;
    private AppWidgetProviderInfo mInfo;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        try {
            mRequest = getIntent().getParcelableExtra(LauncherApps.EXTRA_PIN_ITEM_REQUEST,
                    LauncherApps.PinItemRequest.class);
        } catch (RuntimeException invalid) {
            mRequest = null;
        }
        if (mRequest == null || mRequest.getRequestType() != LauncherApps.PinItemRequest.REQUEST_TYPE_APPWIDGET
                || !mRequest.isValid()) {
            finish();
            return;
        }
        mInfo = mRequest.getAppWidgetProviderInfo(this);
        if (mInfo == null) {
            finish();
            return;
        }
        PackageManager pm = getPackageManager();
        setTitle(R.string.pin_title);
        int pad = dp(20);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(pad, pad, pad, dp(8));
        TextView message = new TextView(this);
        message.setText(getString(R.string.pin_message, mInfo.loadLabel(pm),
                mInfo.providerInfo.applicationInfo.loadLabel(pm)));
        root.addView(message);
        LinearLayout buttons = new LinearLayout(this);
        buttons.setOrientation(LinearLayout.HORIZONTAL);
        buttons.setGravity(Gravity.END);
        Button cancel = new Button(this, null, android.R.attr.buttonBarButtonStyle);
        cancel.setText(R.string.cancel);
        cancel.setOnClickListener(v -> finish());
        Button add = new Button(this, null, android.R.attr.buttonBarButtonStyle);
        add.setText(R.string.pin_add);
        add.setOnClickListener(v -> add());
        buttons.addView(cancel);
        buttons.addView(add);
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        params.topMargin = dp(12);
        root.addView(buttons, params);
        setContentView(root);
    }

    private int dp(float value) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, value,
                getResources().getDisplayMetrics()));
    }

    private void add() {
        WidgetHost host = new WidgetHost(this);
        AppWidgetManager manager = AppWidgetManager.getInstance(this);
        int id = host.allocateAppWidgetId();
        boolean accepted = false;
        try {
            if (mRequest.isValid() && manager.bindAppWidgetIdIfAllowed(id, mInfo.getProfile(),
                    mInfo.provider, null)) {
                Bundle options = new Bundle();
                options.putInt(AppWidgetManager.EXTRA_APPWIDGET_ID, id);
                accepted = mRequest.accept(options);
            }
        } catch (RuntimeException failure) {
            accepted = false;
        }
        if (!accepted) {
            host.deleteAppWidgetId(id);
            Toast.makeText(this, R.string.widget_failed, Toast.LENGTH_SHORT).show();
            finish();
            return;
        }
        WidgetHost.append(this, id, host.getAppWidgetIds());
        // Show the widget where it now is.
        startActivity(new Intent(this, WidgetsActivity.class)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP));
        finish();
    }
}
