/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.printapp;

import android.os.Bundle;
import android.os.CancellationSignal;
import android.os.ParcelFileDescriptor;
import android.print.PageRange;
import android.print.PrintAttributes;
import android.print.PrintDocumentAdapter;
import android.print.PrintDocumentInfo;

import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;

/**
 * A one-page document with one line of text, reporting each call the print framework
 * makes. The page is a small PDF written by hand, so the probe depends on the print
 * service and not on the app process's PDF renderer.
 */
final class OnePageAdapter extends PrintDocumentAdapter {
    private final Runnable mOnStart;
    private final Runnable mOnLayout;

    /** {@code onStart} and {@code onLayout} run after the matching report, on the main thread. */
    OnePageAdapter(Runnable onStart, Runnable onLayout) {
        mOnStart = onStart;
        mOnLayout = onLayout;
    }

    @Override
    public void onStart() {
        Report.line("adapter onStart");
        mOnStart.run();
    }

    @Override
    public void onLayout(PrintAttributes oldAttributes, PrintAttributes newAttributes,
            CancellationSignal cancellationSignal, LayoutResultCallback callback, Bundle extras) {
        boolean preview = extras != null && extras.getBoolean(EXTRA_PRINT_PREVIEW, false);
        Report.line("adapter onLayout preview " + preview);
        if (cancellationSignal.isCanceled()) {
            callback.onLayoutCancelled();
            return;
        }
        PrintDocumentInfo info = new PrintDocumentInfo.Builder("gesher-print-probe.pdf")
                .setContentType(PrintDocumentInfo.CONTENT_TYPE_DOCUMENT)
                .setPageCount(1)
                .build();
        callback.onLayoutFinished(info, true);
        mOnLayout.run();
    }

    @Override
    public void onWrite(PageRange[] pages, ParcelFileDescriptor destination,
            CancellationSignal cancellationSignal, WriteResultCallback callback) {
        try (FileOutputStream out = new FileOutputStream(destination.getFileDescriptor())) {
            out.write(OnePagePdf.bytes(MainActivity.JOB_NAME));
        } catch (IOException e) {
            Report.line("adapter onWrite failed: " + e);
            callback.onWriteFailed(e.toString());
            return;
        }
        Report.line("adapter onWrite 1 page");
        callback.onWriteFinished(new PageRange[] {PageRange.ALL_PAGES});
    }

    @Override
    public void onFinish() {
        Report.line("adapter onFinish");
    }

    /** A minimal PDF 1.4 file: one A4 page showing one line of Helvetica text. */
    static final class OnePagePdf {
        private OnePagePdf() {
        }

        static byte[] bytes(String text) {
            String content = "BT /F1 24 Tf 72 760 Td (" + text + ") Tj ET";
            String[] objects = {
                "<< /Type /Catalog /Pages 2 0 R >>",
                "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
                "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] "
                        + "/Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>",
                "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
                "<< /Length " + content.length() + " >>\nstream\n" + content + "\nendstream",
            };
            StringBuilder pdf = new StringBuilder("%PDF-1.4\n");
            int[] offsets = new int[objects.length];
            for (int i = 0; i < objects.length; i++) {
                offsets[i] = pdf.length();
                pdf.append(i + 1).append(" 0 obj\n").append(objects[i]).append("\nendobj\n");
            }
            int xref = pdf.length();
            pdf.append("xref\n0 ").append(objects.length + 1).append("\n0000000000 65535 f \n");
            for (int offset : offsets) pdf.append(String.format("%010d 00000 n \n", offset));
            pdf.append("trailer\n<< /Size ").append(objects.length + 1)
                    .append(" /Root 1 0 R >>\nstartxref\n").append(xref).append("\n%%EOF\n");
            return pdf.toString().getBytes(StandardCharsets.US_ASCII);
        }
    }
}
