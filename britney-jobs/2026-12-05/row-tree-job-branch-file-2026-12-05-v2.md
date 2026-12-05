# Row-tree guards — confirmation job for Britney (branch route, v2, 2026-12-05 13:50 IST)

## Why this job changed shape
Your 11:07Z verdict said the runbook rows 33bef391 / ec64f015 / e60b882d do not
reproduce from the per-commit patch set, and the rows were marked DO-NOT-USE.
A plumbing recompute on 2026-12-05 (script + log on this branch:
codespace-recompute-script-2026-12-05-v2.sh,
codespace-recompute-dryrun-2026-12-05-1350.log, FAIL_FLAG=0) reproduces all
three runbook rows exactly, full 40 chars, from the sha256-verified patch
texts below on the four-commit merged base. The differing rebuilt values
trace to a different item set: d3a8d2d0bd1622406ac9cedd68008fad2372c4d1 is
items (1,2,3), not neither (1,2,4); 67b6bef0 does not arise from (1,2,4,6).

## What we need from you
1. Independently reproduce the three rows from the patch texts on this
   branch, on the basis below, and confirm or refute each full hash:
   - neither (1,2,4) = 33bef391860816dc8c0fbe379aec25dd4b44437c
   - B-only (1,2,4,6) = ec64f015b15f4f278db4fdc2a051423e66c05214
   - P346 (1,2,3,4,6) = e60b882d9abca59b35013d5bd73c33c187243731
2. State which basis and item set produced your 11:07Z differing values
   (d3a8d2d0… / 67b6bef0…), so the discrepancy is closed by name, not by vote.
3. Confirm the composition columns (gate-blob substitution on
   tools/boot-image/gate.py, test_gate.py, compile.ps1):
   - stack-full (A+B tree 63dabc39931d93562f53dad07fe4a8867c784230):
     P e869466f74d11a3674a62f716f2ca165a8e54226 /
     S 5e12f2c6bcbb70c0835163713260754bbbba7ee8 /
     PS 15b5e0758c9e65fa294cf895132e685a66983b58
   - C5-final (tree 80d462f962d5cf347169efd3e702640198b52e50):
     P d9e6de63ae1939c16c3d4fa99e37dfc17ec4a655 /
     S 8cb15874fc98ba80067887bdc396acaed20ca817 /
     PS e7e6d66eff10f89c63a3e3f38c296f52a2801195
   P = patterns blobs, S = identity-v2 blobs, PS = identity-v2 over patterns.

## Basis (clarified)
55aaf3a318889264994d85f93dc4ad4b82340f6e is the merged-base TREE hash.
Construction: gate head 15ba548f7f2d400d2ce7d3eb25da89dbe85a6d4c
(eagle/gate-kv-primary) + gate patches tr-search, controls-v2, evidence,
evidence-v2 (gate head tree 7dea5bcda1c3a80c98eb09a05b23f619751cfbd8),
merged with mac-apple-silicon head
56c63059407168e629c9f6fac9ab92d61a157777 (merge-tree, clean). Your
"55aaf3a3 base" lead was this tree; the superseded three-commit base was
612446ac4890878c5fdc50b3894df639f2d537e8.

## Items and patch texts (apply in numeric order; sha256 of file)
1. pthread-kill-namespace-fix-2026-12-04.patch
   4844dbb44352bc5d7c1d60702bb87d3336413b322adcc4eca4eb57c9d51478d7
2. packed-relocations-fixture-fix-2026-12-04.patch
   07f9f0b583133c6e6d214367dc93bb751701570cbc4784e5922aeeb25f818a01
3. futex-clock-stub-v2-2026-12-04.patch
   f483ceef4425136bbab1eb59ffd17ff1a7b39d13831efc290ab1ad9c4d044f27
4. elf-ifunc-lookup-resolution-v3-2026-12-04.patch
   38b3f0c78774aa4b115cfc85af0a82b60661e5b7d15003b0c36adcd1ea15c000
5. probe-ifunc-order-v2-2026-12-04.patch
   30b232f2fa482a233028fce0ed9a6225a268249030760b5595b8926ae4cc4b9b
6. futex-registration-v3-rebased-fixed-2026-12-04.patch
   b58a36d3dfd868b11ccc4042afaabdfb07e9f605c2b7d8af1f75c87fdf8df62d
Gate patches (basis construction):
- gate-tr-search-2026-12-04.patch c1a0b38f3980ef1b91633d4712c447d8a67132f5513cc9413ba65b2ab7be42fb
- gate-tr-controls-v2-2026-12-04.patch befa72fa81f92ba9009dc6c5110f18b3acfe11702bc4fa6e9a9368af07fa2073
- gate-tr-evidence-2026-12-04.patch f81216e881c7d96aa8f5c200dd64e8a1fbe46a8bc7c2035bb8b72a12c2d12c43
- gate-tr-evidence-v2-2026-12-04.patch 8c8a36342c1bfd761c95fe9b29913a23a1b4a7401d2e2823acbfaeb015597310
Strings patches (composition columns):
- gate-strings-patterns-2026-12-05.patch 9c0d662562a4d9d220967f5f263b39bdd522c22af684ae336c2abfb71e569224
- gate-strings-identity-v2-2026-12-05.patch ea709fe8c1b63338437d414a0bc957b48b7c9737e8527e44d20f766ad49c73ab

## Row definitions and chains (our recompute, for your check)
- k1 (1) = 0fdc99cf525dcf2c70deb96c86f3adf8d73b3dba
- k2 (1,2) = f8d76d2cb0d20b4196978f0f19b75147cf18ded1
- neither (1,2,4): k2 +4 = 33bef391860816dc8c0fbe379aec25dd4b44437c
- B-only (1,2,4,6): neither +6 = ec64f015b15f4f278db4fdc2a051423e66c05214
- (1,2,3) diagnostic: k2 +3 = d3a8d2d0bd1622406ac9cedd68008fad2372c4d1
- P34 (1,2,3,4) = ca454ebcf5d192055a3572898a47ad43970a7aa4
- P346 (1,2,3,4,6): P34 +6 = e60b882d9abca59b35013d5bd73c33c187243731
- A-only (1,2,3,4,5) = 8a66ab64d2d00abbac0f383765dfd948fa6c3d5d
- A+B full (1,2,3,4,5,6) = 63dabc39931d93562f53dad07fe4a8867c784230
  (convergence: P346 +5 = full, order-independent)

## Output format
Per row: CONFIRMED or REFUTED with your full 40-char tree hash and the
item set + basis you used. For item 2 above: the basis/item-set that
produced d3a8d2d0… and 67b6bef0…. Composition columns: CONFIRMED or your
full P/S/PS hashes. Needed before tonight's Phase 5/6 row landings;
tonight's Codespace recompute governs if your confirmation misses, and
your confirmation then governs Sunday reconciliation. Delivered or handed
back early with a reason.
