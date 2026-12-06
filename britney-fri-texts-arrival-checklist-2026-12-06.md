# Britney Fri texts arrival checklist (texts due Fri 11 Dec 2026 12:00 IST)
Construction guards (design §7.2): transient-null IFUNC has NO IRELATIVE (Lookup-only, .data flag, target returns 43); PLT stub = 3-instruction adrp/ldr/br through GOT slot with JUMP_SLOT, IRELATIVE addend = true resolver, target returns 44; libprobe_null.so has an IRELATIVE, resolver always returns 0. Arrival shape: generator 355 lines, probe source 167 lines.
Post-texts verdicts: S8 load ok; S9 first Lookup null — null NOT recorded, no crash (contrapositive: had 0 been recorded, S10 would return null — S10=43 is the F7 proof); S10 second Lookup → 43; S11 PLT → 44; S12 libprobe_null load fails naming null resolver; S13 same address + ≤2 trace lines same resolved= — log check on elf-probe-run.log (like S5), not probe stdout.
Entry gates: Step 0 size gate — size/sha derive from the arrived text under extraction v2 and are set explicitly per text; Set B is canonical (design §4.1 G1-before-find order; single-file probe vehicles matching text 2): text 1 arrival-verified expectation = 5,098 bytes / 9705a9ac, derived from the arrived text under extraction v2, never silently trusted. Set A 4,516/23ccc420 superseded. Mismatch against the arrived-text values = STOP, apply nothing. Apply in scratch worktree at real head <post-noon head full-40 at arrival>; expected tree computed on the real base (house rule). STOP conditions: size mismatch, apply rc≠0, tree mismatch, construction guard absent.

Steps: 0 size/sha gate (Set B canonical: 5,098 B / 9705a9ac, arrival-verified under extraction v2). 1 clean-tree precondition in scratch worktree at <post-noon head full-40 at arrival>. 2 apply rc captured; rc≠0 = STOP. 3 tree printed and compared to EXPECT_TREE computed on real base; mismatch = STOP. 4 construction-guard greps per text (text 1: identifiers from its own added lines; text 2: gesher_probe_ifunc_null, gesher_probe_ifunc_plt, libprobe_null); absent = STOP.
Text-2 gates: same Steps 0–4 with its own size/sha; tree after each text recorded; S8–S13 read from elf-probe-run.log.
Rehearsal hygiene: staged 5b3382c5 in v3-rehearsal dispositioned 07:57 IST (reset to clean <post-noon head full-40 at arrival>).

Invocation (worktree v3-rehearsal in both checklist and harness):
Text 1: EXPECT_SIZE=5098 EXPECT_SHA=9705a9ac EXPECT_TREE=<computed on <post-noon head full-40 at arrival>> GUARDS="<text-1 guard identifiers extracted from the patch added lines on arrival>" SEQ=1 ./britney-text-verification-harness-2026-12-06.sh <text1>
Text 2: SEQ=2 SEQ1_TREE=<text1 tree> GUARDS="gesher_probe_ifunc_null gesher_probe_ifunc_plt libprobe_null" with its own size/sha/tree.
rc list: 0 pass, 2 size/sha, 3 apply, 4 tree, 5 dirty, 6 guard absent, 7 missing env, 8 wrong HEAD, 9 cd fail, 10 guard present at base.

Text-2 derivation: guards = text 2 construction identifiers from its design on arrival; size/sha from extraction v2 on arrival; EXPECT_TREE computed on <post-noon head full-40 at arrival> after text 1 lands.

Apply-cleanly coverage: harness command per text above; expected rc=0 PASS on clean apply; rc3 = apply-cleanly claim CHALLENGED. Dry-run friday-readiness-dryrun-2026-12-06.log rc=0.

Flow: sequential (text2 applies on text1 tree; EXPECT_TREE per text via git write-tree in v3-rehearsal). Guard→file: gesher_probe_ifunc_null/_plt in tests/mac/elf_loader_probe.cc + make_probe_so.py; libprobe_null in make_probe_so.py. elf-probe-run.log source: workflow run artefact, link recorded in verdict template run-link field.

rc list adds 11 (SEQ2 without SEQ1) and 12 (guard already present). Text-2 invocation: SEQ=2 SEQ1_TREE=<text1 tree>. After rc4/rc12, retry requires SEQ1 re-run.

Guard extraction per text: identifiers from text design (function names, file names) via grep -oE on patch added lines; EXPECT_TREE via write-tree after apply.

BASE_HEAD: fill from post-noon head at arrival (default <post-noon head full-40 at arrival> pre-noon).

Step 0: size/sha derive from arrived text extraction; 4516/23ccc420 defaults are Britney unverified claim, never trusted silently. BASE_HEAD full-40 filled at arrival; EXPECT_TREE computed on that head.
