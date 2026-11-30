/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.webviewlifecycle;

import android.app.Activity;
import android.os.Bundle;
import android.webkit.WebView;
import java.io.File;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;

/** A suffix Windows cannot hold as is ('\' separates names, a trailing dot is dropped) gets its escaped profile. */
public final class EscapedSuffixActivity extends Activity {
    static final String SUFFIX="trailing"+'\\'+"dot.";
    static final String ESCAPED="app_webview_%trailing%005Cdot%002E";
    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        Checks.report(this,"suffix-escaped",()->{
            WebView.setDataDirectorySuffix(SUFFIX);
            Checks.require(SUFFIX.equals(Checks.suffix()));
            Checks.initialized();
            Checks.configure(this);
            File folder=Checks.dataDirectory();
            Checks.require(folder!=null && folder.isDirectory() && folder.getName().equals(ESCAPED)
                    && folder.getParentFile().equals(getDataDir()));
            Checks.require(!new File(getDataDir(),"app_webview_trailing").exists());
            Checks.cookieRoundTrip("https://escaped.gesher.test/");
            Checks.require(new File(folder,"EBWebView").isDirectory());
            try(FileOutputStream output=new FileOutputStream(new File(folder,"lifecycle-owner.txt"))) {
                output.write(SUFFIX.getBytes(StandardCharsets.UTF_8));
            }
            System.out.println("viewlife: directory "+ESCAPED+" escaped=true");
        });
    }
}
