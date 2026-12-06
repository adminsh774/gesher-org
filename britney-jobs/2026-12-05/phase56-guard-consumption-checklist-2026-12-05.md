# Phase 5/6 guard-consumption checklist (2026-12-05 13:50 IST)

Basis: runbook Phase 4 table (L946–1036), Phase 5 (L1037), Phase 6 (L1634),
Phase 6 guards (L179). Recompute evidence: codespace-recompute-script-
2026-12-05-v2.sh + dry-run log 13:50 IST (FAIL_FLAG=0, exit 0);
composition-rows-recompute-2026-12-05-1350.log.

## Row guards — status after the 13:50 recompute
All runbook rows reproduce exactly from sha256-verified patch texts on the
four-commit merged base tree 55aaf3a318889264994d85f93dc4ad4b82340f6e:
- A+B (1,2,3,4,5,6) = 63dabc39931d93562f53dad07fe4a8867c784230
- A only (1,2,3,4,5) = 8a66ab64d2d00abbac0f383765dfd948fa6c3d5d
- B only (1,2,4,6) = ec64f015b15f4f278db4fdc2a051423e66c05214
- neither (1,2,4) = 33bef391860816dc8c0fbe379aec25dd4b44437c
- P346 (1,2,3,4,6) = e60b882d9abca59b35013d5bd73c33c187243731
- P34 (1,2,3,4) = ca454ebcf5d192055a3572898a47ad43970a7aa4
The DO-NOT-USE on 33bef391/ec64f015/e60b882d is liftable on this evidence;
Britney's branch confirmation (job v2) closes it formally. The differing
rebuilt values were a wrong item set: d3a8d2d0bd1622406ac9cedd68008fad2372c4d1
is (1,2,3); 67b6bef0 arises from no (1,2,4,6) computation.

## Which guard gates which landing
- Phase 4 row pick: gates cleared in Phase 0 (A = clock item 3,
  B = futex item 6; point-3 holds item 5). Land the matching row; the
  row's final tree above is the binding guard, with the runbook's
  per-commit numeric chain as the step guard (proof-order intermediates
  0fdc99cf → f8d76d2c → 33bef391 → ec64f015 → e60b882d → 63dabc39 if
  order 1,2,4,6,3,5 was used — verify, report order, do not stop).
  Stop-condition: a tree matching no value in the row's sequence.
  B-only blob proof: futex_darwin 91ab7825f, signal_darwin 307e44fe9,
  futex_eintr_test 997dfbcfd.
- Strings follow-up (Phase 2/4 composition): composition columns gate the
  strings landing on whichever row landed:
  - A+B: P e869466f74d11a3674a62f716f2ca165a8e54226 / S 5e12f2c6bcbb70c0835163713260754bbbba7ee8 / PS 15b5e0758c9e65fa294cf895132e685a66983b58
  - A only: P aab101b6291695ec5ad92a7a73d5cd5fbdacfabf / S 291c89e3c519b699ac7fe5e4f7007b51860cbd27 / PS c8609f44e2d3db48aa23c4258310d876fafd1539
  - neither: P 4a740c8f6d51a68b3eae746196ede24d727cd4e3 / S 4aa512fc5c9b1c7cd3d5647d56d12c20c84953d0 / PS bdb7642351b9f2275bc35588510f1bb02adc327f
  - B only: P a31ae7da87720b8075daaa1116037d0fd5cf5e0c / S 8cf54d26d14212192c60e5e169c0a0b27f82d320 / PS 34404704dc34863f4fc6ccf37bf656f66513a0b6
  - P346: P 284a447622b7db02eeec2150644404026dba3fc9 / S 757fdc8a6ca9a3b0e1f0f07af336bdf424661182 / PS 97e82f9ecc004eed1849769b2521fb5adcb66c64
  Runbook Phase 4 composition lines for "neither-set d3a8d2d0" and
  "B-set 67b6bef0" are superseded (computed on the wrong trees).
- Phase 5 probe reading: on 5-held rows (P34/P346/neither/B-only) the
  probe runs pre-v2 ordering — read elf accordingly. On B-only, the
  probe reads fixed registration without the clock stub — name that
  combination in the verdict report. Probe verdict branches per runbook
  Phase 5 (S1b+S9 attach discriminators; retest exit 3 = accumulation or
  non-deadline hang; read whole log for masked FAILs).
- Phase 6 ART lane (after stack probe verdict): final trees are the
  binding guards (ART 11ef3f79b822a2ec21cdf45e0b6af5a8fe20738a;
  ART+C5 02e2decd4a24f67a9ddea7f47493a1272ca89776; tonight's C5 guard
  27093bda → 80d462f962d5cf347169efd3e702640198b52e50; C5 composition
  P d9e6de63ae1939c16c3d4fa99e37dfc17ec4a655 /
  S 8cb15874fc98ba80067887bdc396acaed20ca817 /
  PS e7e6d66eff10f89c63a3e3f38c296f52a2801195). +ART intermediates
  (full 11ef3f79, A-only cc9480c1, B-only 70f6a74b, neither 8dfe9ec6,
  P346 05e6a3dd, P34 5a304a53) are optional checks only.

## If Britney's confirmation misses tonight
Codespace recompute governs: run codespace-recompute-script-2026-12-05-v2.sh
in the Codespace before any row landing (it rebuilds the merged base from
fetched heads and asserts tree 55aaf3a3…; FAIL_FLAG non-zero = stop).
Fallback file: A+B / A-only values stand; its neither/B-set lines are
superseded by the reproduced rows above. Britney's confirmation then
governs Sunday reconciliation; a mismatch from her stops partial-row
landings Sunday until re-derived (runbook L218).
