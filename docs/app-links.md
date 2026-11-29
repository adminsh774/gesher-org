# Verified Android App Links

Android 12 and later open an `http`/`https` link in an app only when that app is
approved for the link's host: the host verified the app through Digital Asset
Links, or the user selected the app for the host. Otherwise the link opens in
the default browser. Gesher implements the same contract; the default browser is
the PC's own (the Windows default browser, `com.gesher.browser`,
docs/network.md).

## What applications observe

- **Resolution.** For a domain verification intent (an implicit `ACTION_VIEW`
  of an `http`/`https` URI with a valid host, resolved as a default action),
  only the packages with the highest approval for the host remain: verified
  before selected. Every activity start resolves a web link this way, as
  Android's `ActivityTaskSupervisor.resolveIntent` does: an app's
  `startActivity`, a `PendingIntent` sent by anyone (a notification, a widget)
  and a launch from the Windows host alike; `resolveActivity(...,
  MATCH_DEFAULT_ONLY)` answers the same. With no approved package the default
  browser remains: the Windows default browser. An APK cannot outrank it by
  declaring `android:priority` on its browser filter: as AOSP caps unprivileged
  apps' filter priority at 0 (`ComponentResolver.adjustPriority`), an APK's
  priority on a `VIEW` filter counts as at most 0 (the rule Gesher's activity
  resolver already applies). Gesher has no setting to make a browser APK the
  default yet, so only when no Windows browser entry exists do the browser APKs
  remain. When more than one activity remains (several approved apps, or several
  browser APKs without a Windows browser), the start shows Gesher's chooser;
  iteration order never decides. Queries
  without `MATCH_DEFAULT_ONLY`, intents with another category, package-restricted
  and explicit intents are unchanged (AOSP's `isDomainVerificationIntent` and
  `filterCandidatesWithDomainPreferredActivitiesLPrBody`).
- **Collection.** Web domains are the hosts of activity filters with `VIEW`,
  `BROWSABLE`, `DEFAULT` and an `http`/`https` scheme. For apps targeting
  Android 12+, only `android:autoVerify="true"` filters whose schemes are all
  `http`/`https` are verified, each domain on its own; for older targets,
  `autoVerify` on any such filter verifies every `http`/`https`-only web
  filter's domains (AOSP's `DomainVerificationCollector`).
- **`DomainVerificationManager`.** `getDomainVerificationUserState` answers the
  calling package for itself (decided from the caller's UID before any lookup),
  and other callers with `UPDATE_DOMAIN_VERIFICATION_USER_SELECTION` for
  packages visible to them; it reports each web domain as
  `DOMAIN_STATE_VERIFIED`, `_SELECTED` or `_NONE` and the "open supported links"
  preference. `getDomainVerificationInfo`, `queryValidVerificationPackageNames`
  and `setDomainVerificationStatus` belong to the verifier
  (`DOMAIN_VERIFICATION_AGENT`, or the system); selections, the link-handling
  preference and `getOwnersForDomain` need
  `UPDATE_DOMAIN_VERIFICATION_USER_SELECTION`. Permissions are checked before a
  package's existence can be observed, and a permitted caller's package must be
  able to see the target (AOSP's `assertApprovedQuerent` and
  `filterAppAccess`). These are signature/privileged permissions, so ordinary
  apps get `SecurityException`, as on Android. A domain another package has
  verified cannot be selected (`ERROR_UNABLE_TO_APPROVE`); selecting a domain
  removes another package's selection of it. The domain set ID changes whenever
  the package is updated.

## Verification

Gesher's system server is the verifier (`AppLinkVerifier`). For each domain it
requests `https://<domain>/.well-known/assetlinks.json` through the system
server's network stack with Windows' proxy settings and trusted roots. A
wildcard `*.example.com` is requested on its root, one trailing dot is dropped
and an internationalized name is requested in its ASCII (punycode) form. There
is no cleartext request, no redirect is followed, the body is limited to 1 MiB
with `application/json`, a connection or read waits at most 10 s, and a watchdog
ends the whole request, from name resolution to the last byte, after 30 s (the
watchdog disconnects the connection). The bound is tested on the host JVM,
including name resolution. On ART the HTTP stack resolves the name again while
connecting, and that lookup may not be interruptible, so the request can
outlast 30 s by the duration of a hanging system name lookup. The
domain is verified (`STATE_SUCCESS`) only when the statement list grants
`delegate_permission/common.handle_all_urls` to the package name and to every
certificate the package is currently signed with (SHA-256 fingerprints, from the
APK's verified signature).

Differences from Android's verifier, which runs on Google's servers:

- It runs on the user's PC, so it refuses a host whose addresses are not public
  internet addresses (loopback, private, link-local, unique-local, shared and
  reserved ranges), and it checks the address each connection actually reaches
  before TLS starts, so a name that resolves differently at connection time is
  refused too. IPv6 transition addresses (NAT64 `64:ff9b::/96`, 6to4
  `2002::/16`, IPv4-compatible `::a.b.c.d`) count as the IPv4 address they
  embed; `64:ff9b:1::/48` and Teredo are refused. A configured proxy is allowed
  as the connection's peer, but a name that resolves here only to non-public
  addresses is refused before anything is sent to the proxy. Through a proxy the
  proxy's own name resolution decides which address it reaches, so for a name
  that also has public addresses here, Gesher cannot check that address; without
  a proxy, installing an app never makes the system server contact the user's
  own network.
- `include` statements are not followed, and a statement list that starts with
  a UTF-8 byte order mark is not accepted: RFC 8259 forbids sending one, and no
  documentation shows that Android's verifier accepts it.

Failures are recorded honestly in `DomainVerificationInfo`, with
verifier-defined states:

| State | Meaning | Retried |
| --- | --- | --- |
| 1024 | The statement list does not grant this package and signer. | At the next boot or update |
| 1025 | The host answered without a usable statement list (status, redirect, content type, size, syntax). | At the next boot or update |
| 1026 | The host could not be reached (name resolution, connection, TLS, timeout, HTTP 408/429/5xx). | After 1 min, 5 min, 30 min, 2 h and 6 h, then at the next boot or update |
| 1027 | Not requested: the domain is not a DNS name Gesher can request, or the package has no verified signer. | At the next boot or update |
| 1028 | Refused: the host has no public address, or the connection reached a non-public one. | At the next boot or update |

Network work is shared: up to four workers take one domain at a time from a
queue of packages, and each package may use 90 s of network time per round
before its remaining domains wait for the retry, so a package whose hosts never
answer cannot keep other packages unverified. Without a network connection,
links of unverified domains open in the default browser.

## Lifecycle

- State is bound to the exact installed package record. A newly installed,
  updated or booted package has no approval until its declared domains and
  verified signer are read again. That happens at once, without the network: at
  boot for every package before any verification request, and on each install
  or update (which also withdraws a retry still waiting for the old record).
  The boot pass reads the verified signer of every package that declares web
  domains on the starting thread; that work is local and bounded by the number
  of installed packages. Verification requests follow in the background: up to
  four workers take one domain per package in turn, each package has a time
  budget per round, and within a package the least recently attempted domain
  goes first, so hosts that never answer cannot hold back other packages or the
  package's later domains.
- An update by the same signer, or by a signer whose verified proof-of-rotation
  lineage (APK Signature Scheme v3) contains the previous one, keeps verified
  domains and the user's choices while the domains are re-verified with the
  current certificate; an unreachable host does not revoke a verification, a
  definitive answer does.
- Any other signer change discards the previous verification results,
  selections and link-handling preference, and verifies again with the new
  certificate.
- Uninstalling removes the package's state, durably, unless the state already
  belongs to a newer installation of the same package.
- State is kept in the device's `data/system/domain-verification` (written
  atomically, in printable ASCII: internationalized domains as declared are
  stored percent-encoded). An unreadable record is ignored and grants nothing;
  it costs only that package its state, never the other packages' verification
  or the user's choices.

## Not implemented yet

- A Control Center screen for "Open by default" (`APP_OPEN_BY_DEFAULT_SETTINGS`
  opens the app's Control Center page) and a default-browser setting: users
  cannot yet select domains, turn link handling off or choose a browser APK as
  their default; privileged callers can change the first two through the API.
- Dynamic App Links (`setUriRelativeFilterGroups`, Android 15+ relative filters
  from `assetlinks.json`), `FLAG_ACTIVITY_REQUIRE_NON_BROWSER`/`_REQUIRE_DEFAULT`
  and `include` statements.

## Tests

`tools/test_app_links_contracts.py` runs the production verifier against a
local HTTPS server whose throwaway certificate only the test trusts (and whose
loopback address only the test's address policy admits), including redirects,
oversized and malformed lists, punycode, deadlines for name resolution and
dripped headers, and the production address policy against loopback and DNS
rebinding; and the domain state through restarts, updates, rotation, signer
changes, waiting retries, fairness, bounded retries, corrupt state and
uninstall. `AppLinksContractTest` (Windows framework track) runs production
`PackageManagerService` resolution, the collector and the `domain_verification`
Binder service with Android's `IntentFilter`, `ResolveInfo` and
`DomainVerificationManager`; `PendingIntentContractTest`'s App Links case sends
a link through `sendIntentSender` and the host launch, and checks that browser
APKs declaring a higher filter priority do not take an unapproved link from the
Windows browser. Statement-list verdicts in the framework tests are
fixtures.
