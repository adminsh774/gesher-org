#!/bin/bash
if [ $# -ne 1 ]; then echo "STOP arg required: usage harness <patch>"; exit 7; fi
# v9 fail-closed; BASE_HEAD parametrised (default 56c63059) + SEQ; rc 11=SEQ2 without SEQ1 staged tree, 12=SEQ2 guard already present; guard scope tests/mac/ + compat/elf/ (Friday texts touch compat/elf/elf_loader.cc + tests/mac/* — covered). rc: 2 size/sha, 3 apply, 4 tree, 5 dirty, 6 guard, 7 missing env, 8 wrong HEAD, 9 cd fail, 10 base-guard-present.
# add -A disposition: kept deliberately — patch-path staging cannot capture new files a text adds; clean-tree precondition (rc5) bounds what add -A can sweep.
set -u
if [ -z "${EXPECT_TREE:-}" ] || [ -z "${GUARDS:-}" ] || [ -z "${EXPECT_SIZE:-}" ] || [ -z "${EXPECT_SHA:-}" ]; then echo "STOP EXPECT_TREE/GUARDS/EXPECT_SIZE/EXPECT_SHA required"; exit 7; fi
F="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
SIZE=$(wc -c < "$F"); echo "SIZE=$SIZE"
SHA=$(sha256sum "$F" | cut -c1-8); echo "SHA=$SHA"
if [ "$SIZE" != "$EXPECT_SIZE" ] || [ "$SHA" != "$EXPECT_SHA" ]; then echo "STOP size/sha mismatch"; exit 2; fi
cd ~/workspace/v3-rehearsal || exit 9
HEAD=$(git rev-parse HEAD); echo "HEAD=$HEAD"
BASE_FULL=$(git rev-parse ${BASE_HEAD:-56c63059} 2>/dev/null) || { echo "STOP BASE_HEAD unresolvable"; exit 8; }
if [ "${SEQ:-0}" = "2" ] && [ -z "${SEQ1_TREE:-}" ]; then echo "STOP SEQ1_TREE unset"; exit 7; fi
if [ "${SEQ:-0}" = "2" ]; then
  STAGED=$(git write-tree); echo "STAGED=$STAGED"
  if [ "$STAGED" != "$SEQ1_TREE" ]; then echo "STOP SEQ2 without SEQ1 staged tree"; exit 11; fi
  for g in $GUARDS; do if grep -rFq "$g" tests/mac/ compat/elf/; then echo "STOP SEQ2 guard already present: $g"; git reset -q --hard ${BASE_HEAD:-56c63059}; exit 12; fi; done
else
  if [ "$HEAD" != "$BASE_FULL" ]; then echo "STOP wrong HEAD"; exit 8; fi
  if [ -n "$(git status --porcelain)" ]; then echo "STOP dirty tree"; exit 5; fi
  for g in $GUARDS; do if grep -rFq "$g" tests/mac/ compat/elf/; then echo "STOP guard present at base: $g"; exit 10; fi; done
fi
git apply --check "$F"; RC=$?; echo "APPLY_RC=$RC"
if [ "$RC" != "0" ]; then echo "STOP apply failed"; exit 3; fi
git apply "$F" && git add -A && TREE=$(git write-tree); echo "TREE=$TREE"
if [ "$TREE" != "$EXPECT_TREE" ]; then echo "STOP tree mismatch"; git reset -q --hard ${BASE_HEAD:-56c63059}; exit 4; fi
for g in $GUARDS; do if ! grep -rFq "$g" tests/mac/ compat/elf/; then echo "STOP guard absent: $g"; git reset -q --hard ${BASE_HEAD:-56c63059}; exit 6; fi; done
if [ "${SEQ:-0}" = "1" ]; then echo "SEQ1 staged tree $TREE (kept)"; else git reset -q --hard ${BASE_HEAD:-56c63059}; fi
echo "GATES PASS"
# v4 sequential mode: SEQ=1 keeps text1 staged; second invocation with SEQ=2 applies text2 on staged tree, compares EXPECT_TREE, resets.
