# Elf resolver TLS-counter review — job for Britney (branch route, 2026-12-05)

Pick rationale (named per instructions): this job over the futex
TestSignalBeforeWait analysis, because the futex hang needs tonight's
fresh probe trace (probe 163 died on runner capacity; the next probe
fires after tonight's landing) — analysis now would be stale. The elf
trace from probe 162 is complete and reviewable tonight.

## Facts (probe 162, head 56c63059407168e629c9f6fac9ab92d61a157777)
- elf exit code 1 — the sole elf FAIL on probe 162 (fetch=0 cmake=0
  build=1 elf=1 futex test=3; macos-26 leg capacity death).
- The IFUNC resolver read TLS counter 7 at resolve time; ifunc()==42;
  tls_bump 8/9 pass. Twopass v8 already landed the ordering fix (IFUNC
  resolvers run only after TLS preparation) — the residual failure is
  the resolver observing counter 7, i.e. a stale/pre-bump read or a
  counter that legitimately sits at 7 at that point.

## What we need
Review, on mac-apple-silicon head 56c63059 plus stack items 4 and 5:
- elf-ifunc-lookup-resolution-v3-2026-12-04.patch
  (sha256 38b3f0c78774aa4b115cfc85af0a82b60661e5b7d15003b0c36adcd1ea15c000)
- probe-ifunc-order-v2-2026-12-04.patch
  (sha256 30b232f2fa482a233028fce0ed9a6225a268249030760b5595b8926ae4cc4b9b)
against the loader/TLS code (elf_loader.cc, tls.cc, elf_loader_probe.cc
on the branch). Determine:
1. Why the resolver observes TLS counter 7 at resolve time under twopass
   v8 ordering — name the exact read site and the counter's write sites,
   with file/line references.
2. Whether the fix belongs in the loader (re-read the counter after TLS
   preparation, defer the resolver call, or bump ordering) or in the
   probe's expectation (counter 7 is correct at that point and the check
   is misplaced).
3. If a code fix: the patch text, minimal, with the tree it produces on
   the merged base 55aaf3a318889264994d85f93dc4ad4b82340f6e + items
   1,2,3,4,5 (A-only tree 8a66ab64d2d00abbac0f383765dfd948fa6c3d5d) and
   on A+B (63dabc39931d93562f53dad07fe4a8867c784230). If no code fix:
   the reasoned verdict with the probe change specified.

## Output format
Verdict first (loader fix / probe expectation / both), then evidence
(file/line refs, counter read/write sites), then patch text + resulting
trees if applicable. Delivered or handed back early with a reason.
This job rides tonight's branch push alongside the row-tree confirmation
job; it does not gate tonight's landing.
