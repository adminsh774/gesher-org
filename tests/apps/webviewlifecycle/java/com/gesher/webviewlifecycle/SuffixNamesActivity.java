/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.webviewlifecycle;

import android.app.Activity;
import android.app.Application;
import android.os.Bundle;
import android.webkit.WebView;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;

/** Android's rule: only a '/' is rejected. SmartThings' :Core process passes its process name. */
public final class SuffixNamesActivity extends Activity {
    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        Checks.report(this,"suffix-names",()->{
            Checks.require(LifecycleApplication.providerInitiallyNull && LifecycleApplication.setupFailure==null);
            String[] rejected={"../escape","bad/name","/"};
            for(String value:rejected) {
                try { WebView.setDataDirectorySuffix(value); throw new AssertionError("Suffix with a path separator accepted"); }
                catch(IllegalArgumentException expected) { }
                Checks.require(Checks.provider()==null && Checks.suffix()==null);
            }
            String[] accepted={"x\\..\\escape","C:escape","bad|name","bad?name","bad*name","bad\"name","bad<name",
                    "bad>name","..",".","dot.","space ","CON","bad"+(char)0+"name","",
                    new String(new char[244]).replace((char)0,'x')};
            for(String value:accepted) {
                WebView.setDataDirectorySuffix(value);
                Checks.require(value.equals(Checks.suffix()) && Checks.provider()==null);
            }
            String process=Application.getProcessName();
            Checks.require(process.contains(":"));
            WebView.setDataDirectorySuffix(process);
            Checks.require(process.equals(Checks.suffix()));
            Checks.initialized();
            Checks.configure(this);
            String name="app_webview_"+process;
            File folder=new File(getDataDir(),name);
            Checks.require(folder.isDirectory() && folder.equals(Checks.dataDirectory()));
            Checks.require(Arrays.asList(getDataDir().list()).contains(name));
            // WebView2 itself uses the encoded folder: ':' is U+F03A there, not an NTFS stream.
            String userData=Checks.userDataFolder();
            Checks.require(userData!=null && userData.indexOf(':',2)<0 && userData.indexOf((char)0xF03A)>=0);
            Checks.cookieRoundTrip("https://names.gesher.test/");
            Checks.require(new File(folder,"EBWebView").isDirectory());
            System.out.println("viewlife: user-data-hex "+Checks.hex(userData));
            File marker=new File(folder,"lifecycle-owner.txt");
            try(FileOutputStream output=new FileOutputStream(marker)) { output.write(process.getBytes(StandardCharsets.UTF_8)); }
            byte[] bytes=new byte[(int)marker.length()];
            try(FileInputStream input=new FileInputStream(marker)) { Checks.require(input.read(bytes)==bytes.length); }
            Checks.require(process.equals(new String(bytes,StandardCharsets.UTF_8)));
            System.out.println("viewlife: rejected-separator="+rejected.length+" accepted="+accepted.length
                    +" directory "+name);
        });
    }
}
