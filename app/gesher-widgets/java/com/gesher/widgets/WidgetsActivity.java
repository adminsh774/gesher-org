/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.widgets;

import android.app.Activity;
import android.app.AlertDialog;
import android.appwidget.AppWidgetHostView;
import android.appwidget.AppWidgetManager;
import android.appwidget.AppWidgetProviderInfo;
import android.content.ActivityNotFoundException;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.util.SizeF;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.Menu;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.ImageButton;
import android.widget.LinearLayout;
import android.widget.PopupMenu;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.text.Collator;
import java.util.ArrayList;
import java.util.List;

/**
 * Gesher Widgets' window (docs/app-widgets.md): the widgets the user placed, one under the
 * other, each as wide as the window allows (within the widget's resize limits) and as tall
 * as the user chose. Every widget is the provider's real RemoteViews, applied here by the
 * framework's AppWidgetHostView; the size it is shown at is reported to the provider
 * (OPTION_APPWIDGET_MIN/MAX_WIDTH/HEIGHT and OPTION_APPWIDGET_SIZES) whenever it changes.
 */
public final class WidgetsActivity extends Activity {
    private static final int REQUEST_BIND = 1;
    private static final int REQUEST_CONFIGURE = 2;
    private static final int REQUEST_RECONFIGURE = 3;
    /** A height step for Taller and Shorter, in dp. */
    private static final int STEP_DP = 40;

    private WidgetHost mHost;
    private AppWidgetManager mManager;
    private LinearLayout mList;
    private TextView mEmpty;
    /** The widget being added: allocated, waiting for the bind consent or configuration. */
    private int mPending = AppWidgetManager.INVALID_APPWIDGET_ID;
    private AppWidgetProviderInfo mPendingInfo;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        mHost = new WidgetHost(this);
        mManager = AppWidgetManager.getInstance(this);
        if (savedInstanceState != null) {
            mPending = savedInstanceState.getInt("pending", AppWidgetManager.INVALID_APPWIDGET_ID);
        }

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(8);

        LinearLayout bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL | Gravity.END);
        bar.setPadding(pad, pad, pad, 0);
        Button add = new Button(this);
        add.setText(R.string.add_widget);
        add.setOnClickListener(v -> chooseWidget());
        bar.addView(add);
        root.addView(bar, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));

        mEmpty = new TextView(this);
        mEmpty.setText(R.string.empty);
        mEmpty.setGravity(Gravity.CENTER);
        mEmpty.setPadding(dp(24), dp(24), dp(24), dp(24));
        root.addView(mEmpty, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));

        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        mList = new LinearLayout(this);
        mList.setOrientation(LinearLayout.VERTICAL);
        mList.setPadding(pad, pad, pad, pad);
        scroll.addView(mList, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));
        root.addView(scroll, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));
        setContentView(root);
    }

    @Override
    protected void onStart() {
        super.onStart();
        mHost.setOnChange(this::rebuild);
        mHost.startListening();
        rebuild();
    }

    @Override
    protected void onStop() {
        super.onStop();
        mHost.stopListening();
        mHost.setOnChange(null);
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        // A widget pinned from another app while this window was open.
        rebuild();
    }

    @Override
    protected void onSaveInstanceState(Bundle outState) {
        super.onSaveInstanceState(outState);
        outState.putInt("pending", mPending);
    }

    private int dp(float value) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, value,
                getResources().getDisplayMetrics()));
    }

    // --- the panel ----------------------------------------------------------------------------

    private void rebuild() {
        mList.removeAllViews();
        List<Integer> order = WidgetHost.order(this, mHost.getAppWidgetIds());
        List<Integer> shown = new ArrayList<>();
        for (int id : order) {
            if (id == mPending) continue;
            AppWidgetProviderInfo info = mManager.getAppWidgetInfo(id);
            if (info == null) {
                // Its provider's app is gone, or the bind never completed.
                mHost.deleteAppWidgetId(id);
                WidgetHost.forget(this, id);
                continue;
            }
            mList.addView(card(id, info));
            shown.add(id);
        }
        WidgetHost.saveOrder(this, shown);
        mEmpty.setVisibility(shown.isEmpty() ? View.VISIBLE : View.GONE);
    }

    private View card(int id, AppWidgetProviderInfo info) {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable outline = new GradientDrawable();
        outline.setCornerRadius(dp(8));
        outline.setStroke(dp(1), 0x40808080);
        card.setBackground(outline);
        card.setPadding(dp(4), dp(2), dp(4), dp(4));

        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);
        TextView label = new TextView(this);
        label.setText(info.loadLabel(getPackageManager()));
        label.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        label.setSingleLine(true);
        label.setPadding(dp(4), 0, dp(4), 0);
        header.addView(label, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        ImageButton menu = new ImageButton(this);
        menu.setImageResource(android.R.drawable.ic_menu_more);
        menu.setBackground(null);
        menu.setContentDescription(getString(R.string.widget_options));
        menu.setOnClickListener(v -> showMenu(v, id, info));
        header.addView(menu, new LinearLayout.LayoutParams(dp(32), dp(32)));
        card.addView(header);

        AppWidgetHostView view = mHost.createView(this, id, info);
        WidgetFrame frame = new WidgetFrame(this, view, info, height(id, info));
        card.addView(frame, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));

        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        params.bottomMargin = dp(8);
        card.setLayoutParams(params);
        return card;
    }

    /** The user's height, else the widget's own minimum height (at least one step). */
    private int height(int id, AppWidgetProviderInfo info) {
        int chosen = WidgetHost.height(this, id);
        if (chosen > 0) return clampHeight(dp(chosen), info);
        return clampHeight(Math.max(info.minHeight, dp(STEP_DP)), info);
    }

    /** Within minResizeHeight and maxResizeHeight when the widget resizes vertically. */
    private int clampHeight(int px, AppWidgetProviderInfo info) {
        if ((info.resizeMode & AppWidgetProviderInfo.RESIZE_VERTICAL) == 0) {
            return Math.max(info.minHeight, dp(STEP_DP));
        }
        int min = Math.max(dp(STEP_DP), info.minResizeHeight > 0 ? info.minResizeHeight : info.minHeight);
        int max = info.maxResizeHeight > 0 ? Math.max(info.maxResizeHeight, min) : Integer.MAX_VALUE;
        return Math.max(min, Math.min(max, px));
    }

    private void showMenu(View anchor, int id, AppWidgetProviderInfo info) {
        PopupMenu popup = new PopupMenu(this, anchor);
        Menu menu = popup.getMenu();
        boolean vertical = (info.resizeMode & AppWidgetProviderInfo.RESIZE_VERTICAL) != 0;
        int current = height(id, info);
        if (vertical && clampHeight(current + dp(STEP_DP), info) > current) {
            menu.add(0, 1, 0, R.string.menu_taller);
        }
        if (vertical && clampHeight(current - dp(STEP_DP), info) < current) {
            menu.add(0, 2, 0, R.string.menu_shorter);
        }
        if (info.configure != null
                && (info.widgetFeatures & AppWidgetProviderInfo.WIDGET_FEATURE_RECONFIGURABLE) != 0) {
            menu.add(0, 3, 0, R.string.menu_reconfigure);
        }
        menu.add(0, 4, 0, R.string.menu_remove);
        popup.setOnMenuItemClickListener(item -> {
            float density = getResources().getDisplayMetrics().density;
            switch (item.getItemId()) {
                case 1 -> WidgetHost.setHeight(this, id, Math.round(clampHeight(current + dp(STEP_DP), info) / density));
                case 2 -> WidgetHost.setHeight(this, id, Math.round(clampHeight(current - dp(STEP_DP), info) / density));
                case 3 -> configure(id, REQUEST_RECONFIGURE);
                case 4 -> {
                    mHost.deleteAppWidgetId(id);
                    WidgetHost.forget(this, id);
                }
                default -> { return false; }
            }
            rebuild();
            return true;
        });
        popup.show();
    }

    /**
     * A widget's place in the panel: as wide as the window, or the widget's fixed or
     * largest width; as tall as chosen. Its real size, in dp, goes to the provider.
     */
    private static final class WidgetFrame extends FrameLayout {
        private final AppWidgetHostView mView;
        private final AppWidgetProviderInfo mInfo;
        private final int mHeight;
        private int mReportedWidth = -1;
        private int mReportedHeight = -1;

        WidgetFrame(Context context, AppWidgetHostView view, AppWidgetProviderInfo info, int height) {
            super(context);
            mView = view;
            mInfo = info;
            mHeight = height;
            addView(view);
        }

        /** The widget's width in the {@code available} pixels, by its resize mode. */
        private int widgetWidth(int available) {
            if ((mInfo.resizeMode & AppWidgetProviderInfo.RESIZE_HORIZONTAL) == 0) {
                return Math.min(available, Math.max(mInfo.minWidth, 1));
            }
            if (mInfo.maxResizeWidth > 0) {
                return Math.min(available, Math.max(mInfo.maxResizeWidth, mInfo.minResizeWidth));
            }
            return available;
        }

        @Override
        protected void onMeasure(int widthMeasureSpec, int heightMeasureSpec) {
            int available = MeasureSpec.getSize(widthMeasureSpec);
            mView.measure(MeasureSpec.makeMeasureSpec(widgetWidth(available), MeasureSpec.EXACTLY),
                    MeasureSpec.makeMeasureSpec(mHeight, MeasureSpec.EXACTLY));
            setMeasuredDimension(available, mHeight);
        }

        @Override
        protected void onLayout(boolean changed, int left, int top, int right, int bottom) {
            int x = (right - left - mView.getMeasuredWidth()) / 2;
            mView.layout(x, 0, x + mView.getMeasuredWidth(), mView.getMeasuredHeight());
            int width = mView.getWidth();
            int height = mView.getHeight();
            if (width <= 0 || height <= 0 || (width == mReportedWidth && height == mReportedHeight)) return;
            mReportedWidth = width;
            mReportedHeight = height;
            float density = getResources().getDisplayMetrics().density;
            SizeF size = new SizeF(width / density, height / density);
            // After layout: the provider hears the size the widget is really shown at.
            post(() -> mView.updateAppWidgetSize(new Bundle(), List.of(size)));
        }
    }

    // --- adding a widget ----------------------------------------------------------------------

    private void chooseWidget() {
        List<AppWidgetProviderInfo> providers = new ArrayList<>();
        for (AppWidgetProviderInfo info : mManager.getInstalledProviders(
                AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN)) {
            if ((info.widgetFeatures & AppWidgetProviderInfo.WIDGET_FEATURE_HIDE_FROM_PICKER) != 0) continue;
            providers.add(info);
        }
        if (providers.isEmpty()) {
            new AlertDialog.Builder(this).setTitle(R.string.choose_widget)
                    .setMessage(R.string.no_providers)
                    .setPositiveButton(android.R.string.ok, null).show();
            return;
        }
        PackageManager pm = getPackageManager();
        List<String> labels = new ArrayList<>();
        for (AppWidgetProviderInfo info : providers) {
            CharSequence app = info.providerInfo.applicationInfo.loadLabel(pm);
            labels.add(getString(R.string.widget_entry, info.loadLabel(pm), app));
        }
        Collator collator = Collator.getInstance();
        List<Integer> index = new ArrayList<>();
        for (int i = 0; i < providers.size(); i++) index.add(i);
        index.sort((a, b) -> collator.compare(labels.get(a), labels.get(b)));
        CharSequence[] items = new CharSequence[index.size()];
        for (int i = 0; i < items.length; i++) items[i] = labels.get(index.get(i));
        new AlertDialog.Builder(this).setTitle(R.string.choose_widget)
                .setItems(items, (dialog, which) -> add(providers.get(index.get(which))))
                .setNegativeButton(R.string.cancel, null).show();
    }

    private void add(AppWidgetProviderInfo info) {
        int id = mHost.allocateAppWidgetId();
        mPending = id;
        mPendingInfo = info;
        if (mManager.bindAppWidgetIdIfAllowed(id, info.getProfile(), info.provider, null)) {
            bound(id);
            return;
        }
        Intent bind = new Intent(AppWidgetManager.ACTION_APPWIDGET_BIND)
                .putExtra(AppWidgetManager.EXTRA_APPWIDGET_ID, id)
                .putExtra(AppWidgetManager.EXTRA_APPWIDGET_PROVIDER, info.provider)
                .putExtra(AppWidgetManager.EXTRA_APPWIDGET_PROVIDER_PROFILE, info.getProfile());
        try {
            startActivityForResult(bind, REQUEST_BIND);
        } catch (ActivityNotFoundException e) {
            failed(id);
        }
    }

    /** Bound: the widget's first configuration if it needs one, else it is placed. */
    private void bound(int id) {
        AppWidgetProviderInfo info = mManager.getAppWidgetInfo(id);
        if (info == null) {
            failed(id);
            return;
        }
        if (info.configure != null && (info.widgetFeatures
                & AppWidgetProviderInfo.WIDGET_FEATURE_CONFIGURATION_OPTIONAL) == 0) {
            configure(id, REQUEST_CONFIGURE);
            return;
        }
        placed(id);
    }

    private void configure(int id, int request) {
        try {
            mHost.startAppWidgetConfigureActivityForResult(this, id, 0, request, null);
        } catch (ActivityNotFoundException | SecurityException e) {
            if (request == REQUEST_CONFIGURE) failed(id);
        }
    }

    private void placed(int id) {
        mPending = AppWidgetManager.INVALID_APPWIDGET_ID;
        mPendingInfo = null;
        WidgetHost.append(this, id, mHost.getAppWidgetIds());
        rebuild();
    }

    private void failed(int id) {
        mPending = AppWidgetManager.INVALID_APPWIDGET_ID;
        mPendingInfo = null;
        mHost.deleteAppWidgetId(id);
        Toast.makeText(this, R.string.widget_failed, Toast.LENGTH_SHORT).show();
        rebuild();
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        int id = mPending;
        switch (requestCode) {
            case REQUEST_BIND -> {
                if (id == AppWidgetManager.INVALID_APPWIDGET_ID) return;
                if (resultCode == RESULT_OK) bound(id);
                else cancelPending(id);
            }
            case REQUEST_CONFIGURE -> {
                if (id == AppWidgetManager.INVALID_APPWIDGET_ID) return;
                if (resultCode == RESULT_OK) placed(id);
                else cancelPending(id);
            }
            case REQUEST_RECONFIGURE -> rebuild();
            default -> { }
        }
    }

    /** The user declined: the allocated id is given back, as a launcher does. */
    private void cancelPending(int id) {
        mPending = AppWidgetManager.INVALID_APPWIDGET_ID;
        mPendingInfo = null;
        mHost.deleteAppWidgetId(id);
        rebuild();
    }
}
