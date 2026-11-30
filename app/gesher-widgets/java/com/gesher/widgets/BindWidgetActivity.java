/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.widgets;

import android.app.Activity;
import android.appwidget.AppWidgetManager;
import android.appwidget.AppWidgetProviderInfo;
import android.content.ComponentName;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.os.Bundle;
import android.os.Process;
import android.os.UserHandle;
import android.util.TypedValue;
import android.view.Gravity;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.LinearLayout;
import android.widget.TextView;

/**
 * AppWidgetManager.ACTION_APPWIDGET_BIND, as Settings' AllowBindAppWidgetActivity: an app
 * that hosts widgets asks the user to let it bind one. Only the user's Create binds the
 * widget; "Always allow" records the app in the service's bind allowlist, which the user
 * can withdraw by answering again with it unchecked.
 */
public final class BindWidgetActivity extends Activity {
    /** AppWidgetService.EXTRA_BIND_FOR: the app whose own widget id this consent is for. */
    static final String BIND_FOR = "com.gesher.widgets.extra.BIND_FOR";
    private String mCaller;
    private int mId = AppWidgetManager.INVALID_APPWIDGET_ID;
    private ComponentName mProvider;
    private Bundle mOptions;
    private AppWidgetManager mManager;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setResult(RESULT_CANCELED);
        mManager = AppWidgetManager.getInstance(this);
        Intent intent = getIntent();
        // Only a result request names the app asking; a plain start has no one to answer.
        mCaller = getCallingPackage();
        try {
            mId = intent.getIntExtra(AppWidgetManager.EXTRA_APPWIDGET_ID,
                    AppWidgetManager.INVALID_APPWIDGET_ID);
            mProvider = intent.getParcelableExtra(AppWidgetManager.EXTRA_APPWIDGET_PROVIDER,
                    ComponentName.class);
            UserHandle profile = intent.getParcelableExtra(
                    AppWidgetManager.EXTRA_APPWIDGET_PROVIDER_PROFILE, UserHandle.class);
            if (profile != null && !profile.equals(Process.myUserHandle())) mProvider = null;
            mOptions = intent.getBundleExtra(AppWidgetManager.EXTRA_APPWIDGET_OPTIONS);
        } catch (RuntimeException invalid) {
            mProvider = null;
        }
        AppWidgetProviderInfo info = provider(mProvider);
        if (mCaller == null || mId == AppWidgetManager.INVALID_APPWIDGET_ID || info == null) {
            finish();
            return;
        }
        PackageManager pm = getPackageManager();
        CharSequence host = label(pm, mCaller);
        CharSequence app = info.providerInfo.applicationInfo.loadLabel(pm);
        setTitle(R.string.bind_title);

        int pad = dp(20);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(pad, pad, pad, dp(8));
        TextView message = new TextView(this);
        message.setText(getString(R.string.bind_message, host, info.loadLabel(pm), app));
        root.addView(message);
        CheckBox always = new CheckBox(this);
        always.setText(getString(R.string.bind_always, host));
        always.setChecked(mManager.hasBindAppWidgetPermission(mCaller));
        LinearLayout.LayoutParams alwaysParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        alwaysParams.topMargin = dp(12);
        root.addView(always, alwaysParams);

        LinearLayout buttons = new LinearLayout(this);
        buttons.setOrientation(LinearLayout.HORIZONTAL);
        buttons.setGravity(Gravity.END);
        Button cancel = new Button(this, null, android.R.attr.buttonBarButtonStyle);
        cancel.setText(R.string.cancel);
        cancel.setOnClickListener(v -> finish());
        Button create = new Button(this, null, android.R.attr.buttonBarButtonStyle);
        create.setText(R.string.bind_create);
        create.setOnClickListener(v -> create(always.isChecked()));
        buttons.addView(cancel);
        buttons.addView(create);
        LinearLayout.LayoutParams buttonsParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        buttonsParams.topMargin = dp(12);
        root.addView(buttons, buttonsParams);
        setContentView(root);
    }

    private int dp(float value) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, value,
                getResources().getDisplayMetrics()));
    }

    private AppWidgetProviderInfo provider(ComponentName component) {
        if (component == null) return null;
        for (AppWidgetProviderInfo info : mManager.getInstalledProviders()) {
            if (component.equals(info.provider)) return info;
        }
        return null;
    }

    private static CharSequence label(PackageManager pm, String packageName) {
        try {
            ApplicationInfo app = pm.getApplicationInfo(packageName, 0);
            return app.loadLabel(pm);
        } catch (PackageManager.NameNotFoundException e) {
            return packageName;
        }
    }

    private void create(boolean alwaysAllow) {
        boolean bound = false;
        // The system binds only the asking app's own widget id for this consent.
        Bundle options = mOptions == null ? new Bundle() : new Bundle(mOptions);
        options.putString(BIND_FOR, mCaller);
        try {
            bound = mManager.bindAppWidgetIdIfAllowed(mId, Process.myUserHandle(), mProvider, options);
        } catch (RuntimeException failure) {
            // Not this app's to bind, or no longer there: the request is canceled.
        }
        if (alwaysAllow != mManager.hasBindAppWidgetPermission(mCaller)) {
            mManager.setBindAppWidgetPermission(mCaller, alwaysAllow);
        }
        if (bound) {
            setResult(RESULT_OK, new Intent().putExtra(AppWidgetManager.EXTRA_APPWIDGET_ID, mId));
        }
        finish();
    }
}
