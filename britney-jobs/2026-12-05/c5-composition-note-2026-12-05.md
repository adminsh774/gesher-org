# C5-final tree composition — for the row-tree guard confirmation

Question from the 5 Dec confirmation: tree 80d462f9 had no
composition buildable from the patch texts then on the branch.
Here is the full composition. All patch texts named below sit in
this folder beside this note.

## Chain (each step one commit on the previous tree)

Merged base (PR #88 four-commit gate head merged onto
mac-apple-silicon): tree 55aaf3a318889264994d85f93dc4ad4b82340f6e.

Landing stack, in order (texts already on the branch):
pthread-kill → 0fdc99cf; packed → f8d76d2c; clock-v2 → d3a8d2d0;
elf-v3 → ca454ebc; probe-order-v2 → 8a66ab64; futex-fixed →
63dabc39931d93562f53dad07fe4a8867c784230 (stack-full).

Then:
1. B = stack-full + art-compile-layer-v4.patch
   → tree 11ef3f79b822a2ec21cdf45e0b6af5a8fe20738a
2. D = B + 0818 + 0819, where the 0818 step is NOT an application
   to the ART tree: add the 0818 patch text as a new file,
   patches/art/0818-class-linker-checkpoint-test.patch (blob
   6d03511), then apply 0819-gtest-wiring.patch
   → tree d6cef69d1a4d57cb190bc4b917649c15723a8ae8
   (Applying 0818 at the ART root is what the fetch step does
   later; it is not this tree step, and it gives a different
   tree.)
3. cleanup = D + futex-cleanup.patch → tree 70267fa7
4. ptrace = cleanup + ptrace-hostbind-v2.patch → tree 27093bda
5. C5-final = ptrace + c5-mterp-probe-step-v3.patch
   → tree 80d462f9
S1 v3 (futex diagnostic) on 80d462f9 → tree a89138b9.

## Application notes

- art-compile-layer-v4.patch: plain diff, repo-relative paths.
- 0818-checkpoint-path-test.patch: plain diff with ART-relative
  paths (runtime/…). For the D tree step, do not apply it: add
  its text as patches/art/0818-class-linker-checkpoint-test.patch
  (blob 6d03511).
- 0819-gtest-wiring.patch: format-patch (git am), repo-relative.
- futex-cleanup.patch, ptrace-hostbind-v2.patch,
  c5-mterp-probe-step-v3.patch: plain diffs, repo-relative.

## Patch identities (sha256)

- art-compile-layer-v4.patch
  6aa7b733e2907d3917a23ef4f7f5407640766ef2c34ab89f98b98dea07adaff5
- 0818-checkpoint-path-test.patch
  c9c3c828031a0a8a00bf417cc301af311e2b7878f02e8386b6d0db42ff330742
- 0819-gtest-wiring.patch
  db16b613aa2f267fa14bd8a9aa0fc5d3dc8b5bbe2a8efa07e3d57e977fe126d5
- futex-cleanup.patch
  079537f96db60620710963b74f31123daf27e91b8678002ae6a9d33f0be27093
- ptrace-hostbind-v2.patch
  67c570626e51686d0b807e07397f1348ef0c0d59124faee99e7b0dd57d995542
- c5-mterp-probe-step-v3.patch
  92e4206eb9df4f0b132c2e82f40fc2a096367ada9c8317cb42945f9877bc80f5

## Columns to confirm (P = patterns, S = identity-v2, PS = both)

- B (11ef3f79): P 142b9a1f, S a0f4b5fd, PS b33b7410
- D (d6cef69d): P 8cc392ea, S c7ced625, PS d67c79ff
- cleanup (70267fa7): P 06b1a6da, S b98749cc, PS 6713f503
- ptrace (27093bda): P 05c4588d, S 86391046, PS 2de50c91
- C5-final (80d462f9): P d9e6de63, S 8cb15874, PS e7e6d66e

Please reproduce the chain from the patch texts and confirm or
correct each column.
