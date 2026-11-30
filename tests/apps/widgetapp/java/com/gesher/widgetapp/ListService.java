/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.widgetapp;

import android.content.Context;
import android.content.Intent;
import android.widget.RemoteViews;
import android.widget.RemoteViewsService;

/** Three items, named for the list's version; each item click fills in its position. */
public final class ListService extends RemoteViewsService {
    private static final String[] NAMES = {"alpha", "beta", "gamma"};

    @Override
    public RemoteViewsFactory onGetViewFactory(Intent intent) {
        Context context = getApplicationContext();
        return new RemoteViewsFactory() {
            private int mVersion;

            @Override public void onCreate() {
                onDataSetChanged();
            }

            @Override public void onDataSetChanged() {
                mVersion = CounterProvider.state(context).getInt("version", 0);
                Report.line("list data version " + mVersion);
            }

            @Override public void onDestroy() { }

            @Override public int getCount() { return NAMES.length; }

            @Override public RemoteViews getViewAt(int position) {
                RemoteViews item = new RemoteViews(context.getPackageName(), R.layout.item);
                item.setTextViewText(R.id.item, NAMES[position] + mVersion);
                item.setOnClickFillInIntent(R.id.item, new Intent().putExtra("item", position));
                return item;
            }

            @Override public RemoteViews getLoadingView() { return null; }

            @Override public int getViewTypeCount() { return 1; }

            @Override public long getItemId(int position) { return position; }

            @Override public boolean hasStableIds() { return true; }
        };
    }
}
