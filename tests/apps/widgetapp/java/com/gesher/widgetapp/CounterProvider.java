/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.widgetapp;

import android.app.PendingIntent;
import android.appwidget.AppWidgetManager;
import android.appwidget.AppWidgetProvider;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.net.Uri;
import android.os.Bundle;
import android.util.SizeF;
import android.widget.RemoteViews;

import java.util.ArrayList;
import java.util.Arrays;

/**
 * A widget that shows how often it was clicked and the size its host reports, with a
 * list from {@link ListService}. A click is a broadcast PendingIntent back here; an item
 * click fills in the list's PendingIntent template. Every callback is reported.
 */
public final class CounterProvider extends AppWidgetProvider {
    static final String CLICK = "com.gesher.widgetapp.CLICK";
    static final String ITEM = "com.gesher.widgetapp.ITEM";

    static SharedPreferences state(Context context) {
        return context.getSharedPreferences("counter", Context.MODE_PRIVATE);
    }

    @Override
    public void onEnabled(Context context) {
        Report.line("enabled");
    }

    @Override
    public void onDisabled(Context context) {
        Report.line("disabled");
    }

    @Override
    public void onDeleted(Context context, int[] appWidgetIds) {
        Report.line("deleted " + Arrays.toString(appWidgetIds));
    }

    @Override
    public void onUpdate(Context context, AppWidgetManager manager, int[] appWidgetIds) {
        Report.line("update " + Arrays.toString(appWidgetIds));
        for (int id : appWidgetIds) manager.updateAppWidget(id, views(context, manager, id));
    }

    @Override
    public void onAppWidgetOptionsChanged(Context context, AppWidgetManager manager, int id,
            Bundle options) {
        ArrayList<SizeF> sizes = options.getParcelableArrayList(
                AppWidgetManager.OPTION_APPWIDGET_SIZES, SizeF.class);
        Report.line("options " + id + " min " + options.getInt(AppWidgetManager.OPTION_APPWIDGET_MIN_WIDTH)
                + "x" + options.getInt(AppWidgetManager.OPTION_APPWIDGET_MIN_HEIGHT)
                + " max " + options.getInt(AppWidgetManager.OPTION_APPWIDGET_MAX_WIDTH)
                + "x" + options.getInt(AppWidgetManager.OPTION_APPWIDGET_MAX_HEIGHT)
                + " sizes " + sizes);
        manager.updateAppWidget(id, views(context, manager, id));
    }

    @Override
    public void onReceive(Context context, Intent intent) {
        super.onReceive(context, intent);
        AppWidgetManager manager = AppWidgetManager.getInstance(context);
        int id = intent.getIntExtra(AppWidgetManager.EXTRA_APPWIDGET_ID,
                AppWidgetManager.INVALID_APPWIDGET_ID);
        if (CLICK.equals(intent.getAction())) {
            int count = state(context).getInt("count." + id, 0) + 1;
            state(context).edit().putInt("count." + id, count).commit();
            Report.line("click " + id + " count " + count);
            manager.updateAppWidget(id, views(context, manager, id));
        } else if (ITEM.equals(intent.getAction())) {
            int item = intent.getIntExtra("item", -1);
            Report.line("item " + id + " " + item);
            if (item == 2) {
                // The list changes: its next version, through the service, as a provider does.
                int version = state(context).getInt("version", 0) + 1;
                state(context).edit().putInt("version", version).commit();
                manager.notifyAppWidgetViewDataChanged(id, R.id.list);
            } else {
                // Only the text changes; the rest of the widget stays.
                RemoteViews partial = new RemoteViews(context.getPackageName(), R.layout.widget);
                partial.setTextViewText(R.id.text, "item " + item);
                manager.partiallyUpdateAppWidget(id, partial);
            }
        }
    }

    @SuppressWarnings("deprecation")
    static RemoteViews views(Context context, AppWidgetManager manager, int id) {
        Bundle options = manager.getAppWidgetOptions(id);
        int count = state(context).getInt("count." + id, 0);
        RemoteViews views = new RemoteViews(context.getPackageName(), R.layout.widget);
        views.setTextViewText(R.id.text, "count " + count + " size "
                + options.getInt(AppWidgetManager.OPTION_APPWIDGET_MIN_WIDTH) + "x"
                + options.getInt(AppWidgetManager.OPTION_APPWIDGET_MIN_HEIGHT));
        Intent click = new Intent(CLICK).setClass(context, CounterProvider.class)
                .putExtra(AppWidgetManager.EXTRA_APPWIDGET_ID, id);
        views.setOnClickPendingIntent(R.id.text, PendingIntent.getBroadcast(context, id, click,
                PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT));
        Intent list = new Intent(context, ListService.class)
                .putExtra(AppWidgetManager.EXTRA_APPWIDGET_ID, id)
                .setData(Uri.parse("widgetapp://list/" + id));
        views.setRemoteAdapter(R.id.list, list);
        Intent item = new Intent(ITEM).setClass(context, CounterProvider.class)
                .putExtra(AppWidgetManager.EXTRA_APPWIDGET_ID, id);
        views.setPendingIntentTemplate(R.id.list, PendingIntent.getBroadcast(context, 1000 + id,
                item, PendingIntent.FLAG_MUTABLE | PendingIntent.FLAG_UPDATE_CURRENT));
        return views;
    }
}
