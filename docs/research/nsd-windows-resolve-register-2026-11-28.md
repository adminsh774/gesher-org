# N46: NSD resolution, service-info callbacks and registration on Windows

Issue #56 item N46. Builds on the browse/cancel transport of #147
([nsd-windows-browse-2026-11-18.md](nsd-windows-browse-2026-11-18.md)). Earlier
unmerged attempts (#149, #158, #164) imported Android's whole mDNS responder;
this design uses Windows' own responder for registration and keeps only a small
codec for resolution.

## What Windows provides, measured on Windows Server 2025

Measured with the documented `dnsapi.dll` functions from a separate process and a
raw multicast observer on UDP 5353:

| Behaviour | Observation |
| --- | --- |
| `DnsServiceRegister` | Probes (ANY questions with authority), announces PTR/SRV/TXT/A/AAAA, answers queries. Returns `DNS_REQUEST_PENDING`; the completion reports the selected instance name. |
| Name conflict | With another responder (an independent raw-wire peer, or a second local registration) answering for the name, Windows registers `name(1)` and reports it in the completion. |
| `DnsServiceDeRegister` | Sends goodbyes (PTR/SRV/TXT with TTL 0); completes with status 0. It must name the instance Windows selected. |
| Process ends without deregistering (killed) | Windows sends the goodbyes immediately; a later resolve finds nothing. |
| `DnsServiceRegisterCancel` | Before completion: completion arrives with `ERROR_CANCELLED` and nothing is published. After completion: returns 0 but the service stays published, so a completed registration is deregistered instead. |
| TXT from properties | Each string is `key` or `key=` + UTF-8 of the value: `text=שלום=1` exact, an empty value is written as the bare `key`. |
| Instance names | Split at every dot, even an escaped one. A label containing non-ASCII characters is advertised in lower case (`Reg שלום` goes out as `reg שלום`); ASCII names keep their case. |
| `DnsServiceResolve` / `DnsStartMulticastQuery` TXT | TXT strings come back as UTF-16 text: bytes that are not UTF-8 or contain NUL cannot be recovered. |

## Design

**Registration** (`WindowsNsdRegistration`, natives in `compat/net/windows_nsd.cc`):
`DnsServiceRegister` with the computer's DNS host name, the app's port and TXT as
Windows properties. The listener gets `onServiceRegistered` with the name Windows
selected (a conflict rename is visible), `onServiceUnregistered` after the
deregistration completes, and exactly one terminal callback. Registration storage
is freed only after Windows completed every request that refers to it. Client
death and package removal (which force-stops the package's processes) end the
process; Windows then withdraws the service itself.

A request Windows cannot publish exactly fails with `FAILURE_INTERNAL_ERROR`
before reaching Windows, never advertising something else: subtypes (including
legacy subtype syntax and subtype updates), a custom hostname, host addresses or
public key, a custom TTL, offload-only, a TXT value that is empty (`key=`), not
UTF-8 or contains NUL, an instance name containing `.` or `\` (Windows splits the instance name at every dot, even an escaped one, and would advertise a different name), or a non-ASCII
name that is not lower case. Names longer than 63 UTF-8 bytes are cut at a code
point, as Android does. `FLAG_SKIP_PROBING` is accepted; Windows still probes.

**Resolution and subscriptions** (`WindowsNsdResolver`, `MdnsMessage`): one worker
per request opens an IPv4 and an IPv6 socket per selected interface, each bound to
an **ephemeral port** with `SO_EXCLUSIVEADDRUSE` (`IP_IFLIST` confines it to its
interface). It sends multicast questions with the **QU bit** (RFC 6762 section 5.4)
for SRV and TXT, then A/AAAA of the SRV target, and receives the responders' unicast
answers. It never binds UDP 5353:

- Windows Firewall admits a unicast response to a multicast query sent from the same
  socket (its default "unicast response to multicast" allowance), so no inbound rule
  for Gesher's process is involved and no firewall consent dialog is raised;
- Windows' own responder keeps every datagram addressed to port 5353, so a Gesher
  request cannot take unicast mDNS traffic from it.

Measured on Windows Server 2025: Windows' responder answers a QU question from an
ephemeral port with unicast to that port (`DnsServiceRegister`'d service); it does
not answer a non-QU query from an ephemeral port. Windows' own resolve APIs were not
used because they return TXT as UTF-16 text (byte-exact TXT is the contract that
needs the socket path).

The worker waits in one `WSAPoll` over its sockets until a datagram arrives or the
next scheduled question (at most 500 ms, to observe stop requests and interface
changes); it re-reads the interfaces only when `NotifyIpInterfaceChange` /
`NotifyUnicastIpAddressChange` report a change (and every 30 s as a safety net).
Questions back off from 1 s up to 60 s while incomplete. Only responses from port
5353 with opcode QUERY and NOERROR are decoded; malformed messages change nothing. A
result needs an unexpired SRV, a TXT record and at least one address of the SRV
target on the same interface. TXT RDATA is kept byte-exact; cache-flush replaces an
address set; TTL 0 removes a record.

- `resolveService`: first complete result, then the request ends. Without a complete
  answer it ends after 30 s with `onResolveFailed(FAILURE_INTERNAL_ERROR)`: a bound
  Gesher sets (Android's own resolver keeps querying until stopped), so a request on
  a network where nothing answers never hangs without a callback. Type `.` + type,
  hostname without `.local`, IPv4 then IPv6 addresses (link-local scoped to the
  interface), Network, SRV expiration in seconds, attributes parsed as AOSP's
  MdnsServiceInfo (keys lower-cased, first occurrence of a key only, invalid keys and
  attributes past NsdServiceInfo's limits skipped).
- `registerServiceInfoCallback`: every change (SRV, TXT, addresses, interface) is an
  `onServiceUpdated`; loss is `onServiceLost`; the service may return. Goodbyes and
  announcements are multicast to port 5353, which this socket does not hear, so the
  subscription re-asks for the SRV record every 10 s, or at 80% of a record's TTL when that is sooner (responders typically answer an ephemeral port with TTL 10 s, RFC 6762 section 6.7, so the question goes out at 8 s); while that confirmation is outstanding a record reaching its TTL is not dropped, so one lost reply is not a loss
  and treats two unanswered SRV questions a second apart as the service's loss
  (RFC 6762 section 10.5, POOF): a goodbye, an unregistration or a dead peer is
  reported within about 12 s instead of at once. A Network-bound request never falls
  back to another interface.
- Stop/unregister: one `onResolutionStopped` / `onServiceInfoCallbackUnregistered`
  after the worker closed its sockets; a result racing with stop is the only
  terminal callback; nothing reaches the listener after its terminal callback.

**Registration worker**: it blocks on Windows' completion events (a native
condition variable) and on unregistration, with no polling interval; a pending
registration is cancelled from the unregistering thread. A deregistration Windows
completes synchronously (`ERROR_SUCCESS`) is the completion; one that does not
complete within 10 s ends in `onUnregistrationFailed`. A subtype update
(`NSD_ADVERTISING_UPDATE_ONLY`) cannot be published: it is a terminal
`onRegistrationFailed` that retires the listener (AOSP's REGISTER_SERVICE_FAILED),
and the advertisement the app can no longer reach is withdrawn.

**Manager**: listener identity is shared by discovery, resolution, registration
and service-info callbacks (`IllegalArgumentException` on reuse, and when stopping
an unknown or finished listener), and one limit of 200 active requests per manager
covers all of them (`FAILURE_MAX_LIMIT`). Permissions are unchanged: the
constructor and every native entry point enforce INTERNET; NetworkRequest
discovery enforces ACCESS_NETWORK_STATE. Android 16 NSD requires no other
permission (NEARBY_WIFI_DEVICES and local-network rules on main do not apply to it).


## Validation

| Evidence | Scope |
| --- | --- |
| `NsdResolveTransportTest` (107 checks, host JDK and Windows ART) | Production codec, resolver worker and registration worker over explicit fixtures: QU questions, binary TXT, compression, malformed packets, incomplete results, cache flush, goodbye, expiry, POOF loss and return, the resolve bound, interface loss/return, a bounded idle wait, failure, stop, cancellation races, synchronous and missing deregistration completions. |
| `NsdResolveContractTest` (Windows ART; host JVM in the framework workflow through `tools/test_nsd_browse_contracts.py`) | Production NsdManager with explicit backends: values, attribute parsing (lower-cased keys, first occurrence, 1300-byte budget), terminal ordering, subtype-update failure, listener identity, limits, unpublishable registrations. |
| `NsdLoopbackWindowsTest` (Windows CI, IPv4 and IPv6 peer) | Real Windows: three registrar processes register through NsdManager; another process browses, resolves and subscribes; a conflict rename; loss after an unregistration, after the test track terminates a registrar with TerminateProcess (as force-stop and uninstall do) and after a registrar exits without unregistering; address order and link-local scope ids; an independent raw-wire peer answering QU questions with unicast: binary TXT with NUL byte-exact, its own IPv4 or IPv6 address, loss after its goodbye; all sockets and registrations released. |
| Local probes on Windows Server 2025 | The table above; QU and non-QU questions from an ephemeral port against Windows' responder. |

Not exercised: a second physical machine on the network (all evidence is one
machine; in particular a Windows Firewall profile that blocks the unicast response
to multicast, and other vendors' responders' QU behaviour, were not measured), real
adapter loss and return on CI (the interface-change path is covered by fixtures
only), Wi-Fi networks, uninstall end-to-end (it force-stops the package's processes,
the same TerminateProcess path the gate measures), and ordinary-APK permission
enforcement on Windows. Windows does not report a conflict that arises after
registration completed.
