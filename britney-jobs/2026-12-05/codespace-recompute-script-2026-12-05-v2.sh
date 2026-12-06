#!/bin/bash
# Row-guard recompute v2 (2026-12-05 13:50 IST efficiency run).
# Plumbing only: fetch real heads, build the four-commit merged base,
# apply per-commit patch texts via temp indexes, print every row tree.
# No checkout, no repo code run. FAIL_FLAG is set (and exit is non-zero)
# on any mismatch against a trusted value; runbook row trees
# 33bef391/ec64f015/e60b882d are DO-NOT-USE and compared report-only.
#
# Patch provenance: hidden_files patch texts, sha256-verified below
# (prefixes match plumbing-point3-subsets-2026-12-04.sh manifest).
# Items: 1 pthread-kill, 2 packed, 3 clock-v2, 4 elf-v3,
#        5 probe-order-v2, 6 futex-fixed. Numeric order prescribed.
set -u
HF="${1:-$HOME/workspace/goals/gesher-windows-installer-build/hidden_files}"
W=/tmp/gesher-recompute-v2
FAIL_FLAG=0
rm -rf "$W"; mkdir -p "$W"; cd "$W" || exit 1
git init -q .
export GIT_AUTHOR_NAME=guard-check GIT_AUTHOR_EMAIL=guard@local
export GIT_COMMITTER_NAME=guard-check GIT_COMMITTER_EMAIL=guard@local

MAC=56c63059407168e629c9f6fac9ab92d61a157777
GATE=15ba548f7f2d400d2ce7d3eb25da89dbe85a6d4c
BASE_TREE=55aaf3a318889264994d85f93dc4ad4b82340f6e

chk() {
  got=$(sha256sum "$HF/$1" | awk '{print $1}')
  if [ "$got" = "$2" ]; then echo "sha256 OK $1"; else echo "SHA_MISMATCH $1 got=$got want=$2"; FAIL_FLAG=1; fi
}
chk pthread-kill-namespace-fix-2026-12-04.patch 4844dbb44352bc5d7c1d60702bb87d3336413b322adcc4eca4eb57c9d51478d7
chk packed-relocations-fixture-fix-2026-12-04.patch 07f9f0b583133c6e6d214367dc93bb751701570cbc4784e5922aeeb25f818a01
chk futex-clock-stub-v2-2026-12-04.patch f483ceef4425136bbab1eb59ffd17ff1a7b39d13831efc290ab1ad9c4d044f27
chk elf-ifunc-lookup-resolution-v3-2026-12-04.patch 38b3f0c78774aa4b115cfc85af0a82b60661e5b7d15003b0c36adcd1ea15c000
chk probe-ifunc-order-v2-2026-12-04.patch 30b232f2fa482a233028fce0ed9a6225a268249030760b5595b8926ae4cc4b9b
chk futex-registration-v3-rebased-fixed-2026-12-04.patch b58a36d3dfd868b11ccc4042afaabdfb07e9f605c2b7d8af1f75c87fdf8df62d
chk gate-tr-search-2026-12-04.patch c1a0b38f3980ef1b91633d4712c447d8a67132f5513cc9413ba65b2ab7be42fb
chk gate-tr-controls-v2-2026-12-04.patch befa72fa81f92ba9009dc6c5110f18b3acfe11702bc4fa6e9a9368af07fa2073
chk gate-tr-evidence-2026-12-04.patch f81216e881c7d96aa8f5c200dd64e8a1fbe46a8bc7c2035bb8b72a12c2d12c43
chk gate-tr-evidence-v2-2026-12-04.patch 8c8a36342c1bfd761c95fe9b29913a23a1b4a7401d2e2823acbfaeb015597310
chk gate-strings-patterns-2026-12-05.patch 9c0d662562a4d9d220967f5f263b39bdd522c22af684ae336c2abfb71e569224
chk gate-strings-identity-v2-2026-12-05.patch ea709fe8c1b63338437d414a0bc957b48b7c9737e8527e44d20f766ad49c73ab
[ "$FAIL_FLAG" = "0" ] || { echo "FAIL_FLAG=$FAIL_FLAG (patch sha)"; exit 1; }

git fetch -q https://github.com/adminsh774/gesher-org.git \
  mac-apple-silicon:refs/heads/mac-apple-silicon \
  eagle/gate-kv-primary:refs/heads/eagle/gate-kv-primary || { echo FETCH_FAIL; exit 1; }
[ "$(git rev-parse refs/heads/mac-apple-silicon)" = "$MAC" ] || { echo MAC_MISMATCH; exit 1; }
[ "$(git rev-parse refs/heads/eagle/gate-kv-primary)" = "$GATE" ] || { echo GATE_MISMATCH; exit 1; }
echo "heads verified: mac=$MAC gate=$GATE"

apply_cached() {
  GIT_INDEX_FILE="$W/$1" git apply --cached --check "$HF/$2" || { echo "APPLY_CHECK_FAIL $3"; FAIL_FLAG=1; return 1; }
  GIT_INDEX_FILE="$W/$1" git apply --cached "$HF/$2" || { echo "APPLY_FAIL $3"; FAIL_FLAG=1; return 1; }
  echo "$3 tree: $(GIT_INDEX_FILE="$W/$1" git write-tree)"
}
tree_of() { GIT_INDEX_FILE="$W/$1" git write-tree; }
expect() { # label got want trusted(1)/report-only(0)
  if [ "$2" = "$3" ]; then echo "EXPECT OK $1 $2";
  elif [ "$4" = "1" ]; then echo "EXPECT MISMATCH(trusted) $1 got=$2 want=$3"; FAIL_FLAG=1;
  else echo "EXPECT DIFFERS(report-only) $1 got=$2 runbook=$3"; fi
}

# --- four-commit merged base ---
GIT_INDEX_FILE="$W/idx_gate" git read-tree "$GATE"
apply_cached idx_gate gate-tr-search-2026-12-04.patch "gate+tr-search" || exit 1
apply_cached idx_gate gate-tr-controls-v2-2026-12-04.patch "gate+controls-v2" || exit 1
apply_cached idx_gate gate-tr-evidence-2026-12-04.patch "gate+evidence" || exit 1
apply_cached idx_gate gate-tr-evidence-v2-2026-12-04.patch "gate+evidence-v2" || exit 1
SIMGATE=$(git commit-tree "$(tree_of idx_gate)" -p "$GATE" -m "sim gate head (guard check only)")
MERGED_OUT=$(git merge-tree --write-tree "$MAC" "$SIMGATE"); MEC=$?
MERGED_TREE=$(echo "$MERGED_OUT" | head -1)
echo "merge exit: $MEC merged tree: $MERGED_TREE"
[ "$MEC" = "0" ] || { echo MERGE_NOT_CLEAN; exit 1; }
expect "merged-base-tree" "$MERGED_TREE" "$BASE_TREE" 1

# --- numeric chain: base +1 +2 +3 +4 +5 +6 ---
GIT_INDEX_FILE="$W/idx_m" git read-tree "$MERGED_TREE"
cp "$W/idx_m" "$W/idx_c"
apply_cached idx_c pthread-kill-namespace-fix-2026-12-04.patch "k1 +1 pthread_kill" || exit 1
K1=$(tree_of idx_c); expect "k1" "$K1" 0fdc99cf525dcf2c70deb96c86f3adf8d73b3dba 1
apply_cached idx_c packed-relocations-fixture-fix-2026-12-04.patch "k2 +2 packed" || exit 1
K2=$(tree_of idx_c); expect "k2" "$K2" f8d76d2cb0d20b4196978f0f19b75147cf18ded1 1

# neither (1,2,4) and B-only (1,2,4,6) branch off k2
cp "$W/idx_c" "$W/idx_neither"
apply_cached idx_neither elf-ifunc-lookup-resolution-v3-2026-12-04.patch "neither +4 elf_v3" || exit 1
NEITHER=$(tree_of idx_neither)
echo "ROW neither (1,2,4) tree: $NEITHER"
expect "neither-vs-runbook" "$NEITHER" 33bef391860816dc8c0fbe379aec25dd4b44437c 0
cp "$W/idx_neither" "$W/idx_bonly"
apply_cached idx_bonly futex-registration-v3-rebased-fixed-2026-12-04.patch "B-only +6 futex_fixed" || exit 1
BONLY=$(tree_of idx_bonly)
echo "ROW B-only (1,2,4,6) tree: $BONLY"
expect "B-only-vs-runbook" "$BONLY" ec64f015b15f4f278db4fdc2a051423e66c05214 0
case "$BONLY" in 67b6bef0*) echo "B-only matches rebuilt prefix 67b6bef0";; *) echo "B-only rebuilt-prefix 67b6bef0 NOT matched (got $BONLY)";; esac

apply_cached idx_c futex-clock-stub-v2-2026-12-04.patch "k3 +3 clock_v2" || exit 1
K3=$(tree_of idx_c); echo "DIAG (1,2,3) tree: $K3"
expect "k3-label-check" "$K3" d3a8d2d0bd1622406ac9cedd68008fad2372c4d1 1
apply_cached idx_c elf-ifunc-lookup-resolution-v3-2026-12-04.patch "P34 +4 elf_v3" || exit 1
P34=$(tree_of idx_c); echo "ROW P34 (1,2,3,4) tree: $P34"
expect "P34" "$P34" ca454ebcf5d192055a3572898a47ad43970a7aa4 1

cp "$W/idx_c" "$W/idx_p346"
apply_cached idx_p346 futex-registration-v3-rebased-fixed-2026-12-04.patch "P346 +6 futex_fixed" || exit 1
P346=$(tree_of idx_p346); echo "ROW P346 (1,2,3,4,6) tree: $P346"
expect "P346-vs-runbook" "$P346" e60b882d9abca59b35013d5bd73c33c187243731 0

apply_cached idx_c probe-ifunc-order-v2-2026-12-04.patch "A-only +5 probe_order_v2" || exit 1
AONLY=$(tree_of idx_c); echo "ROW A-only (1,2,3,4,5) tree: $AONLY"
expect "A-only" "$AONLY" 8a66ab64d2d00abbac0f383765dfd948fa6c3d5d 1
apply_cached idx_c futex-registration-v3-rebased-fixed-2026-12-04.patch "full +6 futex_fixed" || exit 1
FULL=$(tree_of idx_c); echo "ROW A+B full (1,2,3,4,5,6) tree: $FULL"
expect "full" "$FULL" 63dabc39931d93562f53dad07fe4a8867c784230 1

# order-independence spot check: P346 +5 must equal full
cp "$W/idx_p346" "$W/idx_conv"
apply_cached idx_conv probe-ifunc-order-v2-2026-12-04.patch "CONV P346+5" || exit 1
expect "convergence P346+5=full" "$(tree_of idx_conv)" "$FULL" 1

# --- composition columns for stack-full (gate-blob substitution) ---
# Blobs produced by each strings patch on the merged base, substituted
# into the stack-full tree (eff1145 method).
blob_of() { GIT_INDEX_FILE="$W/$1" git ls-files -s -- "$2" | awk '{print $2}'; }
mode_of() { GIT_INDEX_FILE="$W/$1" git ls-files -s -- "$2" | awk '{print $1}'; }
GATEPY=tools/boot-image/gate.py
TESTPY=tools/boot-image/test_gate.py
COMPILE=tools/boot-image/compile.ps1
echo "composition paths: $GATEPY $TESTPY $COMPILE"
cp "$W/idx_m" "$W/idx_pat"
apply_cached idx_pat gate-strings-patterns-2026-12-05.patch "strings patterns on base" || exit 1
cp "$W/idx_m" "$W/idx_idv2"
apply_cached idx_idv2 gate-strings-identity-v2-2026-12-05.patch "strings identity-v2 on base" || exit 1
subst() { # target_idx src_idx label
  cp "$W/idx_c" "$W/$1"
  for p in "$GATEPY" "$TESTPY" "$COMPILE"; do
    GIT_INDEX_FILE="$W/$1" git update-index --cacheinfo "$(mode_of "$2" "$p"),$(blob_of "$2" "$p"),$p" || { echo "SUBST_FAIL $3 $p"; FAIL_FLAG=1; }
  done
  echo "COMPOSITION $3 tree: $(tree_of "$1")"
}
subst idx_sf_p idx_pat "stack-full P"
expect "stack-full P" "$(tree_of idx_sf_p)" e869466f74d11a3674a62f716f2ca165a8e54226 1
subst idx_sf_s idx_idv2 "stack-full S"
expect "stack-full S" "$(tree_of idx_sf_s)" 5e12f2c6bcbb70c0835163713260754bbbba7ee8 1
# PS: patterns blobs then identity-v2 blobs where they differ (both patches touch the same 3 files; PS = identity-v2 applied over patterns result)
cp "$W/idx_pat" "$W/idx_pssrc"
apply_cached idx_pssrc gate-strings-identity-v2-2026-12-05.patch "strings identity-v2 over patterns" || exit 1
subst idx_sf_ps idx_pssrc "stack-full PS"
expect "stack-full PS" "$(tree_of idx_sf_ps)" 15b5e0758c9e65fa294cf895132e685a66983b58 1

echo "SUMMARY neither=$NEITHER Bonly=$BONLY P34=$P34 P346=$P346 Aonly=$AONLY full=$FULL"
echo "FAIL_FLAG=$FAIL_FLAG"
[ "$FAIL_FLAG" = "0" ] && echo "RECOMPUTE_V2_DONE" || echo "RECOMPUTE_V2_FAILED"
exit "$FAIL_FLAG"
