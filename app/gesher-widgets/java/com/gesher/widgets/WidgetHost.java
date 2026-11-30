/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.widgets;

import android.appwidget.AppWidgetHost;
import android.appwidget.AppWidgetHostView;
import android.appwidget.AppWidgetProviderInfo;
import android.content.Context;
import android.content.SharedPreferences;
import android.view.View;
import android.view.ViewGroup;
import android.widget.AbsListView;

import java.util.ArrayList;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;

/**
 * Gesher Widgets' one AppWidgetHost, and the panel's layout: the order the user placed
 * widgets in and each widget's chosen height, kept in the app's own preferences.
 */
final class WidgetHost extends AppWidgetHost {
    static final int HOST_ID = 1024;
    private static final String PREFS = "panel";
    private static final String ORDER = "order";

    private Runnable mOnChange;

    WidgetHost(Context context) {
        super(context.getApplicationContext(), HOST_ID);
    }

    /** Told (on the main thread) when a widget is removed or the providers change. */
    void setOnChange(Runnable onChange) {
        mOnChange = onChange;
    }

    /** The provider's app was uninstalled, or the provider removed the widget. */
    @Override
    public void onAppWidgetRemoved(int appWidgetId) {
        Runnable onChange = mOnChange;
        if (onChange != null) onChange.run();
    }

    /** Providers were added, updated or removed: the panel shows what is left. */
    @Override
    protected void onProvidersChanged() {
        Runnable onChange = mOnChange;
        if (onChange != null) onChange.run();
    }

    @Override
    protected AppWidgetHostView onCreateView(Context context, int appWidgetId,
            AppWidgetProviderInfo appWidget) {
        return new HostView(context);
    }

    /**
     * A widget's scrolling collections (ListView, GridView, StackView) take part in nested
     * scrolling, so dragging inside them scrolls the collection, not the panel around it.
     */
    static final class HostView extends AppWidgetHostView {
        HostView(Context context) {
            super(context);
        }

        @Override
        protected void prepareView(View view) {
            super.prepareView(view);
            enableNestedScrolling(view);
        }

        private static void enableNestedScrolling(View view) {
            if (view instanceof AbsListView list) list.setNestedScrollingEnabled(true);
            if (view instanceof ViewGroup group) {
                for (int i = 0; i < group.getChildCount(); i++) enableNestedScrolling(group.getChildAt(i));
            }
        }
    }

    private static SharedPreferences prefs(Context context) {
        return context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    /** The host's widgets in the user's order; widgets added elsewhere (a pin) come last. */
    static List<Integer> order(Context context, int[] bound) {
        Set<Integer> live = new LinkedHashSet<>();
        for (int id : bound) live.add(id);
        List<Integer> result = new ArrayList<>();
        String saved = prefs(context).getString(ORDER, "");
        for (String part : saved.split(",")) {
            try {
                int id = Integer.parseInt(part.trim());
                if (live.remove(id)) result.add(id);
            } catch (NumberFormatException ignored) {
                // An empty list.
            }
        }
        List<Integer> added = new ArrayList<>(live);
        java.util.Collections.sort(added);
        result.addAll(added);
        return result;
    }

    static void saveOrder(Context context, List<Integer> order) {
        StringBuilder value = new StringBuilder();
        for (int id : order) {
            if (value.length() > 0) value.append(',');
            value.append(id);
        }
        prefs(context).edit().putString(ORDER, value.toString()).apply();
    }

    static void append(Context context, int id, int[] bound) {
        List<Integer> order = order(context, bound);
        if (!order.contains(id)) order.add(id);
        saveOrder(context, order);
    }

    /** The height the user chose, in dp; 0 for the widget's own default. */
    static int height(Context context, int id) {
        return prefs(context).getInt("height." + id, 0);
    }

    static void setHeight(Context context, int id, int dp) {
        prefs(context).edit().putInt("height." + id, dp).apply();
    }

    static void forget(Context context, int id) {
        prefs(context).edit().remove("height." + id).apply();
    }
}
