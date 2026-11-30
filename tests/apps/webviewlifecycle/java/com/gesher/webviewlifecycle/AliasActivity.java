/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.webviewlifecycle;

import android.app.Activity;
import android.os.Bundle;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;

/**
 * Different suffix text gets its own profile, as on Android, although NTFS would open the
 * existing case variant under Android's name: the suffix is escaped instead.
 */
public final class AliasActivity extends Activity {
    static final String ESCAPED="app_webview_%%0046%0049%0058%0054%0055%0052%0045a";
    private static String marker(File file) throws Exception {
        byte[] bytes=new byte[(int)file.length()];
        try(FileInputStream input=new FileInputStream(file)) { Checks.require(input.read(bytes)==bytes.length); }
        return new String(bytes,StandardCharsets.UTF_8);
    }
    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        Checks.report(this,"suffix-case-alias",()->{
            Checks.require("FIXTUREa".equals(Checks.suffix()));
            File alias=new File(getDataDir(),"app_webview_FIXTUREa");
            File owner=new File(alias,"lifecycle-owner.txt");
            if (!owner.exists()) {
                System.out.println("viewlife: case-alias filesystem-case-sensitive=true");
                return;
            }
            Checks.require("fixtureA".equals(marker(owner)));
            Checks.initialized();
            Checks.configure(this);
            File folder=Checks.dataDirectory();
            Checks.require(Checks.configured() && folder!=null && folder.isDirectory());
            Checks.require(folder.getName().equals(ESCAPED) && folder.getParentFile().equals(getDataDir()));
            Checks.require(!folder.getCanonicalFile().equals(alias.getCanonicalFile()));
            try(FileOutputStream output=new FileOutputStream(new File(folder,"lifecycle-owner.txt"))) {
                output.write("FIXTUREa".getBytes(StandardCharsets.UTF_8));
            }
            Checks.require("fixtureA".equals(marker(owner)));
            System.out.println("viewlife: case-alias separate="+ESCAPED+" owner-intact=true");
        });
    }
}
