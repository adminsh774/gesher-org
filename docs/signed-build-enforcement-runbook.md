# Signed-build enforcement test: runbook

Purpose: settle on real hardware whether the per-thread MAP_JIT write/execute
toggle (F32, compat/posix/src/darwin/jit_toggle.cc) is enforced on a signed,
entitled binary. Hosted runners cannot: their binaries are unentitled and the
write simply succeeds. This tests what F32 built; it adds no toggle behaviour.

Files: tests/mac/signed_enforcement_test.cc, tools/mac/run-signed-enforcement.sh.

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
1. Test regions come from a direct mmap(MAP_JIT), not the mman shim. Consequence: the shim paths (mmap RWX -> MAP_JIT; mprotect routing via JitClassifyProt/JitClassifyRange, registry sync SyncJitRegionCount) are NOT exercised against enforcement. Covering them needs the shim's Darwin entry points callable from a host test (they are Linux-guest-facing); F32 exposes no such entry. The host-independent logic is covered by tests/mac/jit_toggle_test.cc.
2. The test arms F32 by calling JitSetRegionCount(1) itself, since only the shim's registry does that in production.
3. F32 exposes no counter of write sections that were entered but never exited at process exit, so a leaked section is only visible via gesher_jit_write_depth().
4. Not covered: ART's ScopedCodeCacheWrite call sites (patch 0812) and the L10 stub arena; they need the full runtime on the signed candidate.
