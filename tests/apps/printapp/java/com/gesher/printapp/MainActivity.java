/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.printapp;

import android.app.Activity;
import android.content.pm.PackageManager;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.print.PrintJob;
import android.print.PrintJobInfo;
import android.print.PrintManager;

import java.util.List;

/**
 * Asks PrintManager for this app's jobs, prints one page and reports every answer.
 *
 * <p>By default the activity finishes once the print framework asked for the first
 * layout, which comes before the print dialog when Windows has a default printer, or
 * {@link #NO_LAYOUT_MILLIS} after the adapter started when no layout came (no default
 * printer: the dialog is the first step). The job is then canceled, as Android cancels
 * the job of an activity that goes away. With the boolean extra {@code wait_for_dialog}
 * (gesher-app launch --ez wait_for_dialog true) it stays until the job reaches a final
 * state, so that a person can print or cancel in the dialog.
 */
public final class MainActivity extends Activity {
    static final String JOB_NAME = "Gesher print probe";
    private static final String EXTRA_WAIT_FOR_DIALOG = "wait_for_dialog";
    private static final long POLL_MILLIS = 500;
    private static final long WAIT_LIMIT_MILLIS = 10 * 60 * 1000;
    static final long NO_LAYOUT_MILLIS = 10_000;

    private final Handler mMain = new Handler(Looper.getMainLooper());
    private final Runnable mFinishWithoutLayout = this::finishWithoutLayout;
    private PrintJob mJob;
    private boolean mFirstLayoutSeen;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Report.line("FEATURE_PRINTING "
                + getPackageManager().hasSystemFeature(PackageManager.FEATURE_PRINTING));
        PrintManager printing = getSystemService(PrintManager.class);
        if (printing == null) {
            Report.line("no PrintManager");
            finish();
            return;
        }
        Report.line("getPrintJobs before print: " + printing.getPrintJobs().size() + " jobs");
        mJob = printing.print(JOB_NAME,
                new OnePageAdapter(this::onAdapterStart, this::onFirstLayout), null);
        if (mJob == null) {
            Report.line("print returned null");
            finish();
            return;
        }
        Report.line("print returned a job: " + describe(mJob.getInfo()));
        Report.line("getPrintJobs after print: " + describeListing(printing.getPrintJobs()));
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        mMain.removeCallbacks(mFinishWithoutLayout);
        Report.line("done");
    }

    private boolean waitsForDialog() {
        return getIntent().getBooleanExtra(EXTRA_WAIT_FOR_DIALOG, false);
    }

    private void onAdapterStart() {
        if (!waitsForDialog()) mMain.postDelayed(mFinishWithoutLayout, NO_LAYOUT_MILLIS);
    }

    private void finishWithoutLayout() {
        Report.line("no layout within " + NO_LAYOUT_MILLIS / 1000 + " s; finishing");
        finish();
    }

    /** Runs on the main thread when the framework asked for the document's first layout. */
    private void onFirstLayout() {
        if (mFirstLayoutSeen) return;
        mFirstLayoutSeen = true;
        mMain.removeCallbacks(mFinishWithoutLayout);
        if (waitsForDialog()) {
            Report.line("waiting for the print dialog");
            new Thread(this::waitForFinalState, "printapp-wait").start();
        } else {
            Report.line("finishing before the print dialog completes");
            finish();
        }
    }

    private void waitForFinalState() {
        long deadline = System.currentTimeMillis() + WAIT_LIMIT_MILLIS;
        PrintJobInfo info = mJob.getInfo();
        while (!isFinal(info) && System.currentTimeMillis() < deadline) {
            try {
                Thread.sleep(POLL_MILLIS);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                break;
            }
            info = mJob.getInfo();
        }
        Report.line("job ended: " + describe(info));
        runOnUiThread(this::finish);
    }

    private static boolean isFinal(PrintJobInfo info) {
        if (info == null) return true;
        int state = info.getState();
        return state == PrintJobInfo.STATE_COMPLETED || state == PrintJobInfo.STATE_FAILED
                || state == PrintJobInfo.STATE_CANCELED;
    }

    private String describeListing(List<PrintJob> jobs) {
        PrintJob listed = jobs.stream().filter(job -> job.getId().equals(mJob.getId()))
                .findFirst().orElse(null);
        String printed = listed == null ? "the printed job is missing"
                : "the printed job is listed in state " + stateName(listed.getInfo().getState());
        return jobs.size() + " jobs, " + printed;
    }

    private static String describe(PrintJobInfo info) {
        if (info == null) return "no job info";
        return "state " + stateName(info.getState()) + ", label \"" + info.getLabel() + "\"";
    }

    private static String stateName(int state) {
        return switch (state) {
            case PrintJobInfo.STATE_CREATED -> "CREATED";
            case PrintJobInfo.STATE_QUEUED -> "QUEUED";
            case PrintJobInfo.STATE_STARTED -> "STARTED";
            case PrintJobInfo.STATE_BLOCKED -> "BLOCKED";
            case PrintJobInfo.STATE_COMPLETED -> "COMPLETED";
            case PrintJobInfo.STATE_FAILED -> "FAILED";
            case PrintJobInfo.STATE_CANCELED -> "CANCELED";
            default -> "unknown (" + state + ")";
        };
    }
}
