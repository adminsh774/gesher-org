# Testing guide

This guide describes the kinds of tests Gesher has today, what each one proves,
and what it cannot prove. It adds no rules. For policy on tests, read
[CONTRIBUTING.md](../../CONTRIBUTING.md): tests must exercise production
behavior, and mocks belong in isolated tests.

Each section ends with where a new test of that kind must be wired. Wiring
matters: a test that no workflow runs protects nothing.

| Kind | Runs on | Proves | Cannot prove |
|---|---|---|---|
| [Java host contract](#1-java-host-contracts) | JDK on Linux or Windows | production Java logic, against stand-ins for its boundary | ART, Binder transport, Windows behavior |
| [Built-framework contract](#2-built-framework-contracts) | ART on Windows, built `framework.jar` | the same logic with the real framework classes | a real app, real windows |
| [Native host contract](#3-native-host-contracts) | Linux, `cc` or clang, often with sanitizers | production C/C++ logic, against stand-ins for Windows APIs | that the real Windows API behaves as the stand-in does |
| [Windows host test](#4-windows-host-tests) | Windows, `cl /W4 /WX` | production native code against real Windows APIs | UI and hardware states CI runners lack |
| [Device track](#5-device-tracks) | installed runtime on Windows | the built runtime end to end, per area | behavior on hardware the runners lack |
| [Fixture app](#6-fixture-apps) | Gesher's own device | an app-visible contract, with an app written for it | what real apps do |
| [End-to-end with real apps](#7-end-to-end-with-real-apps) | installed Gesher on Windows | that pinned real apps start, draw and respond | anything beyond what the script asserts |

## 1. Java host contracts

**What they are.** A Python driver, `tools/test_<name>.py`, compiles the
unchanged production classes from `app/java/` with `javac`, together with a
Java host that holds the assertions, and runs them on a JDK. The framework
classes come from `--framework-classes`, `--core-classes`, `--app-classes` and
`--java-home` ([`tools/test_activity_finish.py`](../../tools/test_activity_finish.py)).

**Boundary stand-ins.** What the host cannot load (Windows natives, a window)
is replaced at its boundary:

- a small C library the driver builds with `cc`
  ([`tests/activity-finish/framework_host.c`](../../tests/activity-finish/framework_host.c));
- a Java template, `*.java.in`, with a `@MARKER@` where the driver pastes an
  exact production method
  ([`tests/exec/launcher_log_host.java.in`](../../tests/exec/launcher_log_host.java.in),
  filled by [`tools/test_launcher_log_contracts.py`](../../tools/test_launcher_log_contracts.py)).
  The driver fails if the marker or the production boundary changed, so the
  host cannot silently test a copy.

**Proves.** That the production logic gives the asserted result for the inputs
tried, with real file, thread and stream behavior where the JDK provides it.

**Cannot prove.** ART behavior, Binder Parcel transport, Activity callbacks in
an APK or window rendering. [Lifecycle](../lifecycle.md) states this for
`tools/test_task_stack.py`; each driver's docstring states its own limits.

**Negative controls: `--source-ref`.** Many drivers accept `--source-ref REF`.
The driver reads the named production files from `REF` with
`git show REF:path` and compiles those instead of the working tree. The same
assertions then run against the old code.

- The control is meaningful only if it fails. A control that passes on old code
  shows that the assertions do not distinguish old from new.
- Typical use: run with `--source-ref upstream/main` before the change and
  record the failing output, then run without it and record the pass. See the
  "before the change" output in [media-provider.md](../media-provider.md).
- A few drivers take a ref per part instead, for example
  `--controller-source-ref` for one class and `--usage-source-ref` for another
  set ([`tools/test_activity_finish.py`](../../tools/test_activity_finish.py)),
  or `--fixture-ref` for the fixture that matches a historical `--source-ref`
  ([`tools/test_arm64_tls_lifecycle.py`](../../tools/test_arm64_tls_lifecycle.py)).
- Related controls: `--negative-controls` runs built-in broken variants of the
  production source and expects them to fail
  ([`tools/test_memrchr_contracts.py`](../../tools/test_memrchr_contracts.py)).

**How to add one.**

1. Write `tools/test_<name>.py` and the host under `tests/<area>/`.
2. Compile the production file from `app/java/`, never a copy.
3. Add `--source-ref` where the test must fail on old code, and check that it
   does.
4. Wire it into a workflow (see [Wiring](#wiring)).

## 2. Built-framework contracts

**What they are.** Java tests under `tests/dex-services/` compiled by
[`tests/dex-services/build.sh`](../../tests/dex-services/build.sh) against the
built `framework.jar` classes into `services-tests.dex`, with `d8`. The sibling
`tests/dex-*` directories hold other dex test sets with their own builds (for
example `tests/dex-graphics/build.sh`, or
[`tests/build-test-apps.sh`](../../tests/build-test-apps.sh) for
`tests/dex-libcore`, `tests/dex-framework` and `tests/dex-net`). The
`framework` workflow builds the dex
([`framework.yml`](../../.github/workflows/framework.yml)), and Windows device
tracks run it on ART, for example
[`tests/windows/tracks/50-services.ps1`](../../tests/windows/tracks/50-services.ps1).
The fixtures there are shared with host drivers: `tools/test_activity_finish.py`
compiles `tests/dex-services/com/gesher/server/ActivityFinishFixture.java` too.

**Proves.** The service logic against the real framework classes and, on
Windows, on ART with the real `/dev/binder` in gesher-base.

**Cannot prove.** Anything about a real app, a visible window or hardware.

**How to add one.** Put the test under `tests/dex-services/gesher/services/`,
and call it from a track with `RunDex`. `build.sh` compiles every `*.java` under
`tests/dex-services/`, so there is no list to extend.

## 3. Native host contracts

**What they are.** A driver compiles the production C/C++ file, or the exact
function, with a host that replaces Windows APIs by stand-ins, and runs it.
Hosts that need substitution are templates, `*.cc.in`, filled by the driver
([`tests/media/aaudio_lifecycle_host.cc.in`](../../tests/media/aaudio_lifecycle_host.cc.in)
with [`tools/test_aaudio_lifecycle_contracts.py`](../../tools/test_aaudio_lifecycle_contracts.py)).
Where the driver says "baseline", `--source-ref` compiles the old source.

**Sanitizers.** `--sanitize` adds `-fsanitize=address,undefined`
([`tools/test_environment_contracts.py`](../../tools/test_environment_contracts.py)).
CI runs many native contracts with it (search `--sanitize` in
[`ci.yml`](../../.github/workflows/ci.yml)); `--negative-controls` adds the
broken variants.

**Proves.** The logic and its memory and undefined-behavior safety, for the
paths exercised.

**Cannot prove.** That the real Windows API returns what the stand-in returns.
That is what the next two kinds are for. A stand-in lives only in the test host,
never in production code.

**How to add one.** Write `tools/test_<name>.py` and
`tests/<area>/<name>_host.cc.in`, use `--sanitize`, add `--source-ref` or
`--negative-controls`, and wire it.

## 4. Windows host tests

**What they are.** Small C++ programs, named `*_windows_test.cc`
([`tests/credentials/webauthn_windows_test.cc`](../../tests/credentials/webauthn_windows_test.cc),
[`tests/clipboard/access_windows_test.cc`](../../tests/clipboard/access_windows_test.cc)),
and other `*_test.cc` programs (under `tests/native/`, `tests/speech/`,
`tests/tts/` and other area directories), often compiled together with the
production file from `compat/`. Most are built and run in CI by the
`windows-host-contracts` job, for example with

```
cl /nologo /std:c++17 /EHsc /W4 /WX tests/native/launch_failure_text_test.cc /Fe:launch-failure-text-test.exe
```

([`ci.yml`](../../.github/workflows/ci.yml), job `windows-host-contracts`, on
`windows-2022` and `windows-2025`); some are built by an area workflow instead,
for example `access_windows_test.cc` by
[`clipboard-access.yml`](../../.github/workflows/clipboard-access.yml). They run
with no UI.

**Proves.** The production native code builds under MSVC at `/W4 /WX` and gives
the asserted results against real Windows APIs on the runner.

**Cannot prove.** Behavior that needs a user, a window or hardware the runner
does not have (a fingerprint reader, a face camera, printers).

**How to add one.** Write the test, add a step with the `cl` command to
`windows-host-contracts` (or to the area's workflow), and keep the code valid under `/std:c++17`: production
natives are C++20 (see [CMakeLists.txt](../../CMakeLists.txt)), but anything a
`cl` step builds must also compile at `/std:c++17 /W4 /WX`.

## 5. Device tracks

**What they are.** PowerShell scripts in `tests/windows/tracks/`, mostly named
`NN-<name>.ps1`, run by [`tests/windows/run-tests.ps1`](../../tests/windows/run-tests.ps1)
against the CI build output. Each script holds checks of one line of work:
`Check`, `RunDex`, `NoDrive`, `$Dir`, `$root` and `$bcp` come from the runner
([tracks README](../../tests/windows/tracks/README.md)). Checks use real
`dalvikvm.exe`, framework, natives and, for services, binderd and the system
server.

**Shards.** [`tests/windows/test-shards.json`](../../tests/windows/test-shards.json)
assigns every track to exactly one shard and lists helper functions a shard
needs from a track that another shard owns. The `test-shards` job in `ci.yml`
runs each shard the change selects (all seven on a full run) on
`windows-2022` and `windows-2025`; the `test (...)` jobs only require that all
shards passed.

```powershell
pwsh -NoProfile -File tests/windows/run-tests.ps1 dist -Shard native
pwsh -NoProfile -File tests/windows/run-tests.ps1 dist -Shard native -ListTracks
pwsh -NoProfile -File tests/windows/test-test-shards.ps1
```

**Proves.** That the built runtime behaves as asserted on a clean Windows CI
runner.

**Cannot prove.** Behavior on hardware the runner lacks. Those checks need a
manual probe on a real machine and say so.

**How to add one.**

1. Add `tests/windows/tracks/NN-<name>.ps1`.
2. Add its name to one shard's `tracks` in `test-shards.json`.
3. Run `tests/windows/test-test-shards.ps1`. A new, missing or doubly assigned
   track fails it rather than silently losing coverage.

## 6. Fixture apps

**What they are.** Small Android apps in `tests/apps/` (about sixty) written to
exercise one contract through the real framework: `lifecycle`, `components`,
`peer`, `nativeapp`, `media*`, and so on. They are built to APKs by their
`build.sh`. (The plain dex test programs are separate:
`tests/build-test-apps.sh` builds `hello.dex` and `hello.apk` from `tests/dex/`,
and several `tests/dex-*` sets.) Tracks install and drive the apps on the
Gesher device.

**Proves.** An app-visible contract, end to end through the device, for what the
fixture author knew to call.

**Cannot prove.** What apps nobody anticipated call. That gap is why real apps
are tested too.

**How to add one.** Add `tests/apps/<name>/` with its `build.sh`, build it where
the workflow builds its siblings, and drive it from a track.

## 7. End-to-end with real apps

**What it is.** The `e2e` job in `ci.yml` installs the installer the `package`
job built on a clean runner and runs real, unmodified open-source apps pinned in
`tests/e2e/apps.json` by version code and SHA-256
([ADR 0034](../decisions/0034-e2e-real-apps.md), [e2e.md](../e2e.md)). The
driver is `tests/e2e/run-e2e.ps1`. Each app must show a first frame, not blank;
input must change the window; closing must end the process.

**Proves.** That those pinned apps start, draw and respond on the installed
Gesher.

**Cannot prove.** Anything the script does not assert, or any other app. An app
that does not work yet carries a `knownFailure` reason and prints `KNOWN-FAIL`;
it is listed in [e2e.md](../e2e.md), not skipped.

**How to add one.** Add an entry with its version code and SHA-256 to
`tests/e2e/apps.json`. Apps are downloaded in CI only.

## Wiring

A test runs only if something invokes it. The places are:

| Place | Used for |
|---|---|
| [`ci.yml`](../../.github/workflows/ci.yml) | most `tools/test_*.py` host contracts, `windows-host-contracts`, `test-shards`, `e2e` |
| other files in [`.github/workflows/`](../../.github/workflows) | area workflows, for example `framework.yml` (framework build and its contracts) |
| [`tools/ci/preflight_plan.py`](../../tools/ci/preflight_plan.py) | classifies each `artifact-preflight` step into a group (`metadata`, `native`, `media`, `java`, `platform`), and maps the `tools/test_*.py` scripts it lists in `SCRIPT_GROUPS` to their groups, so that a change selects the checks it affects; a change to a script not listed there runs the full set |
| [`tests/windows/test-shards.json`](../../tests/windows/test-shards.json) | which shard owns a device track |

`preflight_plan.py` enforces its own inventory: its `validate_steps` rejects a
dropped, repeated or unclassified `artifact-preflight` step. Add a step to
`artifact-preflight` and its group in the same change.

`tools/ci/select_pr_jobs.py` reads these to decide which jobs a pull request
runs. A path that is not classified runs the full set.

## Where to read next

- [Windows tracks README](../../tests/windows/tracks/README.md): shards and runtime file contracts.
- [Process environment ownership](environment-ownership.md) and
  [bionic stream contracts](bionic-stream-contracts.md): two worked
  descriptions of contracts and their tests.
- [Lifecycle](../lifecycle.md), [media provider](../media-provider.md) and
  [Bluetooth](../bluetooth.md): examples of `--source-ref` controls and their
  stated limits.
- The docstring of each `tools/test_*.py` driver.
