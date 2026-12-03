# Signed-build enforcement test: runbook

Purpose: settle on real hardware whether the per-thread MAP_JIT write/execute
toggle (F32, compat/posix/src/darwin/jit_toggle.cc) is enforced on a signed,
entitled binary. Hosted runners cannot: their binaries are unentitled and the
write simply succeeds. This tests what F32 built; it adds no toggle behaviour.

Files: tests/mac/signed_enforcement_test.cc (service level), tests/mac/signed_shim_test.cc + signed_shim_stubs.cc (shim route), tools/mac/build-signed-tests.sh, tools/mac/run-signed-enforcement.sh.

## Which test proves what
- `se-direct` (signed_enforcement_test.cc): the F32 toggle SERVICE on a region made by a direct mmap(MAP_JIT) and armed with JitSetRegionCount(1). Service-level control: proves enforcement exists on this machine and F32's depth logic is right. Logs: control.log, main.log. Check names `SE-CHECK`.
- `se-shim` (signed_shim_test.cc): the INTEGRATION level. Region created by the shim's mmap (compat/posix/src/darwin/mman_darwin.cc, linked for real over jit_toggle.cc), driven only by the shim's mprotect, with NO JitSetRegionCount call: proves registry registration, the shim's mprotect validation (PROT_NONE, partial range, unbalanced RX refused with EINVAL and nothing toggled), nesting, a region created inside a write section, per-thread behaviour and munmap unregistration, all against real enforcement. Logs: shim-control.log, shim-main.log. Check names `SH-CHECK` (H1..H11).
- Read both verdicts. se-shim ENFORCED + se-direct ENFORCED = the shipping route is enforced. se-direct ENFORCED but se-shim F32-DEFECT = a shim-route bug (the SH-CHECK line names it). Both use the same verdict signatures below.


## Machine requirements
- Apple silicon Mac (not a VM / hosted runner: paravirtual guests can differ), macOS 14 or newer. Record `sw_vers`.
- Xcode command line tools (clang++, codesign). Repo checkout on the branch under test.
- SIP and AMFI at defaults (do NOT set amfi_get_out_of_my_way or disable SIP). Record `csrutil status`.
- Signing identity: ad-hoc ("-") is enough for allow-jit on Apple silicon; run once ad-hoc, and once with a Developer ID if one exists (`security find-identity -v -p codesigning`).

## Run
    cd <repo root>
    tools/mac/run-signed-enforcement.sh            # ad-hoc
    tools/mac/run-signed-enforcement.sh "Developer ID Application: NAME (TEAMID)"
Logs: build/signed-enforcement/control.log and main.log. Send both logs, the
`sw_vers` / `csrutil status` output and the identity used.

Do not run under lldb, Instruments or with DYLD_* variables: a debugger can
turn faults into stops and weaken the result. Run from Terminal directly.

## What the script does
1. Builds one binary (test + jit_toggle.cc), copies it.
2. Signs `se-entitled` with Hardened Runtime + com.apple.security.cs.allow-jit; signs `se-unentitled` with Hardened Runtime only.
3. Prints the codesign entitlement dumps. Required: entitled dump shows allow-jit and flags include `runtime`; unentitled dump shows no allow-jit.
4. Runs the unentitled control, then the entitled test.

## Pass / fail signatures
Control (unentitled): `UNENTITLED-RESULT: MAP_JIT mmap refused ...`, exit 0 = good. Exit 4 (mmap succeeded) means the entitlement is not load-bearing on this machine: the entitled result below is then not trustworthy; report it.

Entitled test, last lines `SE-SUMMARY ...` then one verdict (exit code in brackets):
- `SE-VERDICT: ENFORCED` [0]: all 10 checks PASS. The toggle is enforced and F32 logic holds on real hardware.
- `SE-VERDICT: NOT-ENFORCED ...` [2]: E1 or E2 or F3 shows `FAIL`: a store in EXEC mode, an exec in WRITE mode, or a store after the outermost exit did not fault. The toggle is not enforced here; the region verdict does not transfer. Report which check and macOS version.
- `SE-VERDICT: F32-DEFECT ...` [1]: enforcement holds but an F32 logic check (F1, F2, F4, F5, F6, F7, or control E3) failed; the SE-CHECK line names it. A fault inside a child shows as FAIL, not a crash of the run.
- `SE-VERDICT: ENV-BROKEN ...` [3]: first MAP_JIT mmap refused in the entitled binary: signing/entitlement problem. Check the codesign dump in step 3; do not interpret as enforcement data.

Checks (grep `SE-CHECK`):
- E1 store in EXEC mode must fault; E2 exec in WRITE mode must fault (both die by SIGBUS/SIGSEGV in a forked child); E3 raw toggle positive control.
- F1 enter/exit writable inside, executable and read-only after; F2 nested inner exit keeps thread writable (the defect F32 fixes); F3 store after outermost exit faults; F4 depth 3 gives exactly 1 write + 1 exec host toggle (counted via F32's JitSetBackend hook, still performing the real toggle); F5 unbalanced exit returns -1, counted, thread stays EXEC; F6 region created inside an open write section keeps WRITE; F7 worker thread toggles independently while main thread executes.

Expected on enforcing hardware: every line PASS.

## Hook gaps (named, none added)
1. CLOSED by se-shim: the shim route is exercised against enforcement (mmap RWX -> MAP_JIT registration, mprotect routing, registry sync). se-direct still makes its region directly: it is the service-level control. Host-independent logic stays covered by tests/mac/jit_toggle_test.cc.
2. CLOSED for se-shim (registration comes from the shim's mmap; no self-arming). se-direct still self-arms, deliberately.
3. F32 exposes no counter of write sections that were entered but never exited at process exit, so a leaked section is only visible via gesher_jit_write_depth().
4. Not covered: ART's ScopedCodeCacheWrite call sites (patch 0812) and the L10 stub arena; they need the full runtime on the signed candidate.
