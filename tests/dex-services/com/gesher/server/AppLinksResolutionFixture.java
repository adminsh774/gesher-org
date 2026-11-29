/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.content.Context;
import android.content.ContextWrapper;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.content.pm.Signature;
import android.content.pm.verify.domain.DomainVerificationInfo;
import android.content.pm.verify.domain.DomainVerificationManager;
import android.content.pm.verify.domain.DomainVerificationUserState;
import android.content.pm.verify.domain.IDomainVerificationManager;
import android.net.Uri;
import android.os.Binder;
import android.os.IBinder;
import android.os.Parcel;
import android.os.RemoteException;

import com.android.internal.pm.parsing.pkg.PackageImpl;
import com.android.internal.pm.pkg.component.ParsedActivityImpl;
import com.android.internal.pm.pkg.component.ParsedIntentInfoImpl;

import java.io.File;
import java.lang.reflect.Field;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import sun.misc.Unsafe;

/**
 * Verified App Links through the production PackageManagerService resolution, AppLinkDomains
 * collector, DomainVerifications state and the domain_verification Binder service, with
 * Android's real IntentFilter/ResolveInfo and the public DomainVerificationManager. The
 * statement-list verdicts are a fixture verifier (the HTTPS verifier has its own host
 * contracts, tools/test_app_links_contracts.py); background work runs when the test says.
 */
public final class AppLinksResolutionFixture {
    private static final String VERIFIED = "fixture.links.verified", UNVERIFIED = "fixture.links.unverified",
            BROWSER = "fixture.links.browser", EAGER_BROWSER = "fixture.links.eager.browser",
            HOST = "links.example", OTHER_HOST = "other.example",
            WINDOWS = BrowserPackageSupport.PACKAGE;
    private static int checks;
    private static Unsafe unsafe;

    private static void check(boolean condition, String name) {
        if (!condition) throw new AssertionError(name);
        checks++;
    }

    private static void field(Class<?> type, Object target, String name, Object value) throws Exception {
        Field field = type.getDeclaredField(name);
        field.setAccessible(true);
        field.set(target, value);
    }

    private static ParsedIntentInfoImpl web(boolean autoVerify, String... hosts) {
        ParsedIntentInfoImpl info = new ParsedIntentInfoImpl();
        info.setHasDefault(true);
        IntentFilter filter = info.getIntentFilter();
        filter.addAction(Intent.ACTION_VIEW);
        filter.addCategory(Intent.CATEGORY_DEFAULT);
        filter.addCategory(Intent.CATEGORY_BROWSABLE);
        filter.addDataScheme("http");
        filter.addDataScheme("https");
        for (String host : hosts) filter.addDataAuthority(host, null);
        filter.setAutoVerify(autoVerify);
        return info;
    }

    private static ApkPackage apk(String name, int uid, byte signer, long version, ParsedIntentInfoImpl... filters)
            throws Exception {
        PackageImpl parsed = (PackageImpl) PackageImpl.forTesting(name, "/fixture/" + name + "/base.apk");
        parsed.setEnabled(true);
        parsed.setTargetSdkVersion(36);
        parsed.setProcessName(name);
        ParsedActivityImpl activity = new ParsedActivityImpl();
        activity.setName(name + ".LinkActivity");
        activity.setPackageName(name);
        activity.setProcessName(name);
        activity.setEnabled(true);
        activity.setExported(true);
        for (ParsedIntentInfoImpl filter : filters) activity.addIntent(filter);
        parsed.addActivity(activity);
        parsed.hideAsFinal();
        ApkPackage pkg = (ApkPackage) unsafe.allocateInstance(ApkPackage.class);
        field(ApkPackage.class, pkg, "packageName", name);
        field(ApkPackage.class, pkg, "parsed", parsed);
        field(ApkPackage.class, pkg, "apkPath", "/fixture/" + name + "/base.apk");
        field(ApkPackage.class, pkg, "mDataDir", "/fixture/" + name + "/data");
        Field uidField = ApkPackage.class.getDeclaredField("mUid");
        uidField.setAccessible(true);
        uidField.setInt(pkg, uid);
        field(ApkPackage.class, pkg, "sharedLibraries", SharedLibraryGraph.EMPTY);
        Field checked = ApkPackage.class.getDeclaredField("mSigningIdentityChecked");
        checked.setAccessible(true);
        checked.setBoolean(pkg, true);
        field(ApkPackage.class, pkg, "mVerifiedSignatures", new Signature[]{new Signature(new byte[]{signer, 7, 7})});
        return pkg;
    }

    private static PackageManagerService pm(Map<String, ApkPackage> packages) throws Exception {
        PackageManagerService pm = (PackageManagerService) unsafe.allocateInstance(PackageManagerService.class);
        field(PackageManagerService.class, pm, "mPackages", packages);
        field(PackageManagerService.class, pm, "mRemoving", Map.of());
        field(PackageManagerService.class, pm, "mUriHandlers", new WindowsUriHandlers(null));
        var policy = PermissionPolicy.class.getDeclaredConstructor(PackageManagerService.class);
        policy.setAccessible(true);
        field(PackageManagerService.class, pm, "mPermissions", policy.newInstance(pm));
        return pm;
    }

    private static void publish(PackageManagerService pm, Map<String, ApkPackage> packages) throws Exception {
        field(PackageManagerService.class, pm, "mPackages", new LinkedHashMap<>(packages));
    }

    private static Intent link(String host) {
        return new Intent(Intent.ACTION_VIEW, Uri.parse("https://" + host + "/path?q=1"));
    }

    private static String resolved(PackageManagerService pm, Intent intent) {
        ResolveInfo info = pm.resolveIntent(intent, null, PackageManager.MATCH_DEFAULT_ONLY, 0);
        return info == null ? null : info.activityInfo.packageName;
    }

    @SuppressWarnings("unchecked")
    private static List<String> queried(PackageManagerService pm, Intent intent, long flags) {
        List<String> names = new ArrayList<>();
        for (ResolveInfo info : (List<ResolveInfo>) pm.queryIntentActivities(intent, null, flags, 0).getList()) {
            names.add(info.activityInfo.packageName);
        }
        return names;
    }

    private static final class Tasks implements DomainVerifications.Scheduler {
        final List<Runnable> tasks = new ArrayList<>();
        @Override public DomainVerifications.Cancellable schedule(Runnable task, long delaySeconds) {
            tasks.add(task);
            return () -> tasks.remove(task);
        }
        void run() { while (!tasks.isEmpty()) tasks.remove(0).run(); }
    }

    public static int run(boolean binder) throws Exception {
        checks = 0;
        Field theUnsafe = Unsafe.class.getDeclaredField("theUnsafe");
        theUnsafe.setAccessible(true);
        unsafe = (Unsafe) theUnsafe.get(null);
        File state = Files.createTempDirectory("gesher-app-links").toFile();
        File file = new File(state, "system/domain-verification");

        ApkPackage verified = apk(VERIFIED, 12101, (byte) 1, 1, web(true, HOST));
        ApkPackage unverified = apk(UNVERIFIED, 12102, (byte) 2, 1, web(false, HOST, OTHER_HOST));
        ParsedIntentInfoImpl browserFilter = web(false);
        browserFilter.getIntentFilter().addCategory(Intent.CATEGORY_APP_BROWSER);
        ApkPackage browser = apk(BROWSER, 12103, (byte) 3, 1, browserFilter);
        Map<String, ApkPackage> installed = new LinkedHashMap<>();
        installed.put(UNVERIFIED, unverified);
        installed.put(VERIFIED, verified);
        installed.put(BROWSER, browser);
        PackageManagerService pm = pm(installed);

        // The collector reads declared domains and the verified signer.
        DomainVerifications.Declared declared = AppLinkDomains.declare(verified);
        check(declared.autoVerifyDomains.equals(Set.of(HOST)) && declared.webDomains.equals(Set.of(HOST)),
                "autoVerify web domains collected");
        check(declared.signers.equals(List.of(AppLinkDomains.fingerprint(new byte[]{1, 7, 7}))), "verified signer fingerprint");
        DomainVerifications.Declared plain = AppLinkDomains.declare(unverified);
        check(plain.autoVerifyDomains.isEmpty() && plain.webDomains.equals(Set.of(HOST, OTHER_HOST))
                && plain.signers.equals(List.of(AppLinkDomains.fingerprint(new byte[]{2, 7, 7}))),
                "web domains without autoVerify: collected, bound to the signer for selections");
        check(AppLinkDomains.declare(browser).webDomains.isEmpty(), "a browser declares no domain");

        // Without any engine or approval, a link goes to the browsers, never to an
        // unverified app; package-restricted and non-default queries are unchanged.
        check(WINDOWS.equals(resolved(pm, link(HOST))), "unapproved link resolves to the PC's default browser, not an installed browser APK: " + resolved(pm, link(HOST)));
        check(queried(pm, link(HOST), PackageManager.MATCH_DEFAULT_ONLY)
                        .equals(List.of(BrowserPackageSupport.PACKAGE)),
                "default-only query lists only browsers: " + queried(pm, link(HOST), PackageManager.MATCH_DEFAULT_ONLY));
        check(queried(pm, link(HOST), 0).containsAll(List.of(UNVERIFIED, VERIFIED, BROWSER)),
                "a query without MATCH_DEFAULT_ONLY lists every handler");
        check(UNVERIFIED.equals(resolved(pm, link(HOST).setPackage(UNVERIFIED))), "explicit package resolves");
        Intent browsable = link(HOST).addCategory(Intent.CATEGORY_BROWSABLE);
        check(queried(pm, browsable, PackageManager.MATCH_DEFAULT_ONLY).equals(List.of(BrowserPackageSupport.PACKAGE)),
                "a BROWSABLE default link is a domain verification intent");
        check(queried(pm, browsable, 0).contains(UNVERIFIED), "a BROWSABLE link without MATCH_DEFAULT_ONLY is not");

        Map<String, Integer> verdicts = new LinkedHashMap<>();
        verdicts.put(HOST, DomainVerifications.STATE_SUCCESS);
        List<String> requests = new ArrayList<>();
        Tasks tasks = new Tasks();
        DomainVerifications engine = new DomainVerifications(AppLinkDomains.packages(pm), (domain, name, signers) -> {
            requests.add(name + " " + domain + " " + signers);
            Integer verdict = verdicts.get(domain);
            return verdict == null ? DomainVerifications.STATE_UNREACHABLE : verdict;
        }, file, tasks);
        field(PackageManagerService.class, pm, "mDomainVerifications", engine);
        engine.start();
        check(WINDOWS.equals(resolved(pm, link(HOST))), "nothing approved before verification runs");
        tasks.run();
        check(requests.equals(List.of(VERIFIED + " " + HOST + " " + declared.signers)),
                "only the autoVerify package was verified: " + requests);
        check(VERIFIED.equals(resolved(pm, link(HOST))), "verified link resolves to its app");
        check(queried(pm, link(HOST), PackageManager.MATCH_DEFAULT_ONLY).equals(List.of(VERIFIED)),
                "only the verified handler is offered");
        check(WINDOWS.equals(resolved(pm, link(OTHER_HOST))), "another host still opens in the browser");
        // A browser APK cannot take unapproved links from the Windows default browser by
        // declaring android:priority (AOSP caps unprivileged filter priority at 0).
        ParsedIntentInfoImpl eagerFilter = web(false);
        eagerFilter.getIntentFilter().setPriority(1);
        installed.put(EAGER_BROWSER, apk(EAGER_BROWSER, 12104, (byte) 4, 1, eagerFilter));
        check(WINDOWS.equals(resolved(pm, link(OTHER_HOST))), "a priority-1 browser APK outranked the Windows browser");
        check(queried(pm, link(OTHER_HOST), PackageManager.MATCH_DEFAULT_ONLY).equals(List.of(WINDOWS)),
                "a priority-1 browser APK was offered next to the Windows browser: "
                        + queried(pm, link(OTHER_HOST), PackageManager.MATCH_DEFAULT_ONLY));
        check(VERIFIED.equals(resolved(pm, link(HOST))), "a priority-1 browser APK took a verified link");
        installed.remove(EAGER_BROWSER);

        DomainVerificationManager manager = manager(service(pm, binder));
        DomainVerificationInfo info = manager.getDomainVerificationInfo(VERIFIED);
        check(info != null && info.getHostToStateMap().equals(Map.of(HOST, DomainVerificationInfo.STATE_SUCCESS)),
                "verification info reports the verified host");
        check(manager.getDomainVerificationInfo(UNVERIFIED) == null, "no autoVerify domains: no verification info");
        DomainVerificationUserState user = manager.getDomainVerificationUserState(VERIFIED);
        check(user.isLinkHandlingAllowed() && user.getHostToStateMap()
                .equals(Map.of(HOST, DomainVerificationUserState.DOMAIN_STATE_VERIFIED)), "user state reports verification");
        check(manager.getDomainVerificationUserState(UNVERIFIED).getHostToStateMap().equals(
                Map.of(HOST, DomainVerificationUserState.DOMAIN_STATE_NONE, OTHER_HOST,
                        DomainVerificationUserState.DOMAIN_STATE_NONE)), "unverified domains reported as none");
        check(manager.queryValidVerificationPackageNames().equals(List.of(VERIFIED)), "verifiable packages");
        check(manager.getOwnersForDomain(HOST).size() == 1
                && manager.getOwnersForDomain(HOST).first().getPackageName().equals(VERIFIED)
                && !manager.getOwnersForDomain(HOST).first().isOverrideable(), "verified owner");

        // The user's choices.
        manager.setDomainVerificationLinkHandlingAllowed(VERIFIED, false);
        check(WINDOWS.equals(resolved(pm, link(HOST))), "link handling off sends links to the browser");
        manager.setDomainVerificationLinkHandlingAllowed(VERIFIED, true);
        check(VERIFIED.equals(resolved(pm, link(HOST))), "link handling on again");
        UUID unverifiedId = manager.getDomainVerificationUserState(UNVERIFIED).getIdentifier();
        check(manager.setDomainVerificationUserSelection(unverifiedId, Set.of(HOST), true)
                == DomainVerificationManager.ERROR_UNABLE_TO_APPROVE, "a verified domain is not reassigned by selection");
        check(manager.setDomainVerificationUserSelection(unverifiedId, Set.of("absent.example"), true)
                == DomainVerificationManager.ERROR_UNKNOWN_DOMAIN, "undeclared domain refused");
        check(manager.setDomainVerificationUserSelection(unverifiedId, Set.of(OTHER_HOST), true)
                == DomainVerificationManager.STATUS_OK, "user selects a domain");
        check(UNVERIFIED.equals(resolved(pm, link(OTHER_HOST))), "selected domain resolves to the selected app");
        check(manager.getOwnersForDomain(OTHER_HOST).first().isOverrideable(), "selected owner is overrideable");
        check(manager.setDomainVerificationUserSelection(unverifiedId, Set.of(OTHER_HOST), false)
                == DomainVerificationManager.STATUS_OK && WINDOWS.equals(resolved(pm, link(OTHER_HOST))),
                "deselected domain returns to the browser");

        // A signer change: the replaced record is never approved, and the new signer is
        // verified on its own (here its statement is missing).
        UUID before = manager.getDomainVerificationUserState(VERIFIED).getIdentifier();
        ApkPackage resigned = apk(VERIFIED, 12101, (byte) 9, 2, web(true, HOST));
        installed.put(VERIFIED, resigned);
        publish(pm, installed);
        check(WINDOWS.equals(resolved(pm, link(HOST))), "replaced package has no approval before reconciliation");
        verdicts.put(HOST, DomainVerifications.STATE_NOT_GRANTED);
        engine.packageChanged(VERIFIED);
        tasks.run();
        check(WINDOWS.equals(resolved(pm, link(HOST))), "new signer without a statement is not verified");
        info = manager.getDomainVerificationInfo(VERIFIED);
        check(info.getHostToStateMap().get(HOST) == DomainVerifications.STATE_NOT_GRANTED, "failure recorded honestly");
        check(!info.getIdentifier().equals(before), "update changes the domain set ID");
        verdicts.put(HOST, DomainVerifications.STATE_SUCCESS);
        ApkPackage updated = apk(VERIFIED, 12101, (byte) 9, 3, web(true, HOST));
        installed.put(VERIFIED, updated);
        publish(pm, installed);
        engine.packageChanged(VERIFIED);
        tasks.run();
        check(VERIFIED.equals(resolved(pm, link(HOST))), "re-verified after the publisher's statement returns");
        check(Files.readString(file.toPath()).contains("verified " + HOST + " 1"), "verification is durable");

        // Uninstall revokes.
        installed.remove(VERIFIED);
        publish(pm, installed);
        engine.packageRemoved(VERIFIED, updated);
        check(WINDOWS.equals(resolved(pm, link(HOST))), "uninstalled handler is gone");
        try {
            manager.getDomainVerificationUserState(VERIFIED);
            throw new AssertionError("uninstalled package kept its state");
        } catch (PackageManager.NameNotFoundException expected) {
            checks++;
        }
        check(!Files.readString(file.toPath()).contains(VERIFIED + " "), "uninstall removed the durable record");
        return checks;
    }

    private static IDomainVerificationManager service(PackageManagerService pm, boolean binder) throws Exception {
        // gesher-app is on the boot class path and this fixture is not: package-private
        // production types are reached reflectively, as the other server fixtures do.
        var constructor = Class.forName("com.gesher.server.DeviceServices$DomainVerificationService")
                .getDeclaredConstructor(PackageManagerService.class);
        constructor.setAccessible(true);
        IDomainVerificationManager implementation = (IDomainVerificationManager) constructor.newInstance(pm);
        if (!binder) return implementation;
        StandIn.setStrict(true);
        IBinder target = StandIn.of(IDomainVerificationManager.class, implementation).asBinder();
        return IDomainVerificationManager.Stub.asInterface(new Binder() {
            @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
                    throws RemoteException {
                return target.transact(code, data, reply, flags);
            }
        });
    }

    private static DomainVerificationManager manager(IDomainVerificationManager service) {
        Context context = new ContextWrapper(null) {
            @Override public int getUserId() { return 0; }
        };
        return new DomainVerificationManager(context, service);
    }
}
