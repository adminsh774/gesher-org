/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.content.pm.Signature;
import android.net.Uri;
import android.os.Build;
import android.util.Patterns;

import com.android.internal.pm.pkg.component.ParsedActivity;
import com.android.internal.pm.pkg.component.ParsedIntentInfo;

import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.Collection;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;

/**
 * The Android side of Verified App Links (docs/app-links.md): which web domains a package
 * declares, as AOSP's {@code DomainVerificationCollector} collects them, and how a web
 * intent's candidates are narrowed to approved handlers, as {@code ComputerEngine}'s
 * {@code filterCandidatesWithDomainPreferredActivitiesLPrBody} does.
 */
public final class AppLinkDomains {
    private AppLinkDomains() {
    }

    /** AOSP bounds the collected domains (MAX_DOMAINS_BYTE_SIZE); so does Gesher. */
    static final int MAX_DOMAINS = 1000;

    private static boolean validHost(String host) {
        if (host == null || host.isEmpty()) return false;
        if (host.startsWith("*.")) host = host.substring(2);
        return Patterns.DOMAIN_NAME.matcher(host).matches();
    }

    /**
     * The domains of activity filters that handle web URIs (VIEW, BROWSABLE, DEFAULT and an
     * http/https scheme). With {@code autoVerify}, only {@code android:autoVerify="true"}
     * filters whose schemes are all http/https count, as for apps targeting Android 12+.
     */
    private static Set<String> collect(List<ParsedActivity> activities, boolean autoVerify) {
        Set<String> result = new LinkedHashSet<>();
        for (ParsedActivity activity : activities) {
            for (ParsedIntentInfo info : activity.getIntents()) {
                IntentFilter filter = info.getIntentFilter();
                if (autoVerify && !filter.getAutoVerify()) continue;
                if (!filter.hasCategory(Intent.CATEGORY_DEFAULT) || !filter.handlesWebUris(autoVerify)) continue;
                for (int i = 0; i < filter.countDataAuthorities(); i++) {
                    String host = filter.getDataAuthority(i).getHost();
                    if (validHost(host) && result.size() < MAX_DOMAINS) result.add(host);
                }
            }
        }
        return result;
    }

    /** Whether any filter asks for verification (IntentFilter.needsVerification). */
    private static boolean needsVerification(List<ParsedActivity> activities) {
        for (ParsedActivity activity : activities) {
            for (ParsedIntentInfo info : activity.getIntents()) {
                IntentFilter filter = info.getIntentFilter();
                if (filter.getAutoVerify() && filter.handlesWebUris(true)) return true;
            }
        }
        return false;
    }

    /** A certificate's SHA-256 as asset links write it: upper-case hex pairs joined by ':'. */
    public static String fingerprint(byte[] certificate) {
        byte[] digest;
        try {
            digest = MessageDigest.getInstance("SHA-256").digest(certificate);
        } catch (NoSuchAlgorithmException impossible) {
            throw new IllegalStateException(impossible);
        }
        StringBuilder out = new StringBuilder(digest.length * 3);
        for (int i = 0; i < digest.length; i++) {
            if (i > 0) out.append(':');
            out.append(Character.toUpperCase(Character.forDigit(digest[i] >> 4 & 0xf, 16)));
            out.append(Character.toUpperCase(Character.forDigit(digest[i] & 0xf, 16)));
        }
        return out.toString();
    }

    /**
     * What {@code pkg} declares. The verified signer is read only for a package with web
     * domains, whose verification and selections it binds (it can read the APK); an
     * unverifiable signer yields no signers, so none of the package's domains can be verified.
     */
    public static DomainVerifications.Declared declare(ApkPackage pkg) {
        List<ParsedActivity> activities = pkg.parsed.getActivities();
        Set<String> web = collect(activities, false);
        Set<String> auto;
        if (pkg.parsed.getTargetSdkVersion() >= Build.VERSION_CODES.S) {
            auto = collect(activities, true);
        } else {
            // Before Android 12, autoVerify on any web filter asked to verify every
            // http/https-only web filter's domains (DomainVerificationCollector legacy).
            auto = needsVerification(activities) ? collectWebOnly(activities) : Set.of();
        }
        List<String> signers = new ArrayList<>();
        List<String> lineage = new ArrayList<>();
        if (!web.isEmpty()) {
            Signature[] signatures = pkg.verifiedSignatures();
            if (signatures != null) {
                for (Signature signature : signatures) signers.add(fingerprint(signature.toByteArray()));
                // The verified proof-of-rotation lineage (APK Signature Scheme v3), which
                // ApkPackage.updateContinuityFrom accepts as the same publisher.
                Signature[] past;
                try {
                    past = pkg.verifiedSigningDetails().getPastSigningCertificates();
                } catch (SecurityException invalidLineage) {
                    past = null; // no continuity can be claimed from it
                }
                if (past != null) {
                    for (Signature signature : past) lineage.add(fingerprint(signature.toByteArray()));
                }
            }
        }
        return new DomainVerifications.Declared(pkg, pkg.parsed.getLongVersionCode(), web, auto,
                signers, lineage);
    }

    private static Set<String> collectWebOnly(List<ParsedActivity> activities) {
        Set<String> result = new LinkedHashSet<>();
        for (ParsedActivity activity : activities) {
            for (ParsedIntentInfo info : activity.getIntents()) {
                IntentFilter filter = info.getIntentFilter();
                if (!filter.hasCategory(Intent.CATEGORY_DEFAULT) || !filter.handlesWebUris(true)) continue;
                for (int i = 0; i < filter.countDataAuthorities(); i++) {
                    String host = filter.getDataAuthority(i).getHost();
                    if (validHost(host) && result.size() < MAX_DOMAINS) result.add(host);
                }
            }
        }
        return result;
    }

    /** DomainVerificationUtils.isDomainVerificationIntent. */
    static boolean isDomainVerificationIntent(Intent intent, long flags) {
        if (!intent.isWebIntent()) return false;
        String host = intent.getData().getHost();
        if (host == null || host.isEmpty() || !Patterns.DOMAIN_NAME.matcher(host).matches()) return false;
        Set<String> categories = intent.getCategories();
        int count = categories == null ? 0 : categories.size();
        if (count > 2) return false;
        if (count == 2) {
            return intent.hasCategory(Intent.CATEGORY_DEFAULT) && intent.hasCategory(Intent.CATEGORY_BROWSABLE);
        }
        boolean defaultByFlags = (flags & PackageManager.MATCH_DEFAULT_ONLY) != 0;
        if (count == 0 || intent.hasCategory(Intent.CATEGORY_BROWSABLE)) return defaultByFlags;
        return intent.hasCategory(Intent.CATEGORY_DEFAULT);
    }

    /**
     * Narrows the activities an implicit web intent resolves to. For a domain verification
     * intent (an http/https VIEW link started or resolved as a default action), only the
     * packages with the highest approval for the host remain; with none approved, the
     * default browser does: the PC's own default browser ({@link BrowserPackageSupport}).
     * An APK cannot outrank it by declaring a filter priority: as AOSP's
     * ComponentResolver.adjustPriority does for unprivileged apps (and Gesher's
     * ActivityOptionsResolver for every APK's VIEW filter), an APK's priority on a VIEW
     * filter counts as at most 0. Gesher has no user setting for a default browser APK,
     * so the Windows browser wins; only without it do the browser APKs remain. With no
     * browser, every candidate remains. Other intents are unchanged. More than one
     * remaining candidate is a choice for the user (ActivityTaskManagerService shows the
     * chooser), never decided by iteration order.
     */
    static List<ResolveInfo> filter(Intent intent, long flags, List<ResolveInfo> candidates,
            DomainVerifications verifications) {
        if (candidates.isEmpty() || !isDomainVerificationIntent(intent, flags)) return candidates;
        Uri data = intent.getData();
        String host = data.getHost();
        List<ResolveInfo> browsers = new ArrayList<>();
        List<ResolveInfo> approved = new ArrayList<>();
        int highest = DomainVerifications.APPROVAL_NONE;
        for (ResolveInfo candidate : candidates) {
            // Every candidate's package is checked for approval, browsers included (AOSP's
            // filterToApprovedApp); browsers are also kept for the fallback below.
            if (candidate.handleAllWebDataURI) browsers.add(candidate);
            String packageName = candidate.activityInfo != null ? candidate.activityInfo.packageName : null;
            int level = verifications == null ? DomainVerifications.APPROVAL_NONE
                    : verifications.approval(packageName, host);
            if (level == DomainVerifications.APPROVAL_NONE || level < highest) continue;
            if (level > highest) {
                approved.clear();
                highest = level;
            }
            approved.add(candidate);
        }
        if (!approved.isEmpty()) return approved;
        if (browsers.isEmpty()) return candidates;
        // The default browser, if no other browser match has a higher effective priority.
        ResolveInfo preferred = null;
        int maxPriority = Integer.MIN_VALUE;
        for (ResolveInfo browser : browsers) {
            int priority = effectivePriority(browser);
            maxPriority = Math.max(maxPriority, priority);
            if (isHostBrowser(browser) && (preferred == null || effectivePriority(preferred) < priority)) {
                preferred = browser;
            }
        }
        if (preferred != null && effectivePriority(preferred) >= maxPriority) {
            List<ResolveInfo> result = new ArrayList<>(1);
            result.add(preferred);
            return result;
        }
        return browsers;
    }

    /**
     * A browser match's priority for an App Links (VIEW) resolution. The PC's own browser
     * entry keeps its priority; an installed APK's VIEW filter counts as at most 0, the
     * rule ActivityOptionsResolver applies (AOSP: ComponentResolver.adjustPriority caps
     * unprivileged apps at 0), so declaring android:priority cannot capture links.
     */
    static int effectivePriority(ResolveInfo match) {
        return isHostBrowser(match) ? match.priority : Math.min(match.priority, 0);
    }

    /**
     * The PC's own browser entry, not an installed APK that took its package name: the
     * entry belongs to the system server's own UID, as BrowserPackageSupport creates it.
     */
    static boolean isHostBrowser(ResolveInfo match) {
        return match.activityInfo != null
                && BrowserPackageSupport.isBrowserPackage(match.activityInfo.packageName)
                && match.activityInfo.applicationInfo != null
                && match.activityInfo.applicationInfo.uid == android.os.Process.myUid();
    }

    /** Whether a start of {@code intent} is an App Links resolution (implicit, web, default). */
    static boolean resolvesAsAppLink(Intent intent) {
        return intent != null && intent.getComponent() == null && intent.getPackage() == null
                && intent.getSelector() == null && isDomainVerificationIntent(intent,
                        PackageManager.MATCH_DEFAULT_ONLY);
    }

    /** The production package boundary over the package manager's published records. */
    public static DomainVerifications.Packages packages(PackageManagerService pm) {
        return new DomainVerifications.Packages() {
            @Override public Object current(String packageName) {
                ApkPackage pkg = pm.get(packageName);
                return pkg == null || pm.isRemovalPending(packageName) ? null : pkg;
            }

            @Override public DomainVerifications.Declared declare(String packageName) {
                Object current = current(packageName);
                return current == null ? null : AppLinkDomains.declare((ApkPackage) current);
            }

            @Override public Collection<String> installed() {
                return new ArrayList<>(pm.packageSnapshot().keySet());
            }
        };
    }
}
