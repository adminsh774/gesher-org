#!/usr/bin/env bash
# Verify the arm64 boot image on a real Apple-silicon Mac.
#
# Hosted macOS CI cannot run this: ART cannot map its heap there (paravirtual
# GPU/VM limits), so this runs on a test Mac against the CI artifact
# "boot-image-arm64" (boot.art/.oat/.vdex, boot-framework.art,
# boot-gesher-app.art, MANIFEST.json).
#
# usage: verify-boot-image.sh [options] <dalvikvm> <boot-image-dir> <dex>
#   -c CLASS    main class in the dex            (default gesher.Hello)
#   -m MARKER   success marker the dex prints    (default "Hello from ART")
#   -b BCP      -Xbootclasspath value (colon-separated jars); or env GESHER_BCP
#   -t SECONDS  run timeout                      (default 120)
#   -h          help
# Exit 0 only when the artifact matches its manifest, dalvikvm exits 0,
# prints MARKER, shows the "gesher: boot image loaded" line (the image
# actually loaded; GESHER_REQUIRE_BOOT_IMAGE=1 forbids the imageless
# fallback) and shows no failure signature. Exit 1 on a diagnosed failure,
# 2 on usage/setup errors.
# Env: VERIFY_SKIP_HOST_CHECK=1 skips the Darwin/arm64 host check (tests only).
set -u

CLASS=gesher.Hello
MARKER="Hello from ART"
BCP="${GESHER_BCP:-}"
TIMEOUT=120

usage() { sed -n '2,/^set -u/p' "$0" | sed '$d' | sed 's/^# \{0,1\}//'; }

while getopts "c:m:b:t:h" opt; do
  case $opt in
    c) CLASS=$OPTARG ;;
    m) MARKER=$OPTARG ;;
    b) BCP=$OPTARG ;;
    t) TIMEOUT=$OPTARG ;;
    h) usage; exit 0 ;;
    *) usage >&2; exit 2 ;;
  esac
done
shift $((OPTIND - 1))
if [ $# -ne 3 ]; then usage >&2; exit 2; fi
VM=$1; IMGDIR=$2; DEX=$3

die() { echo "SETUP ERROR: $*" >&2; exit 2; }

if [ -z "${VERIFY_SKIP_HOST_CHECK:-}" ]; then
  [ "$(uname -s)" = Darwin ] || die "not macOS ($(uname -s)); run on a real Apple-silicon Mac"
  [ "$(uname -m)" = arm64 ] || die "not arm64 ($(uname -m)); Rosetta/Intel Macs are not a valid target"
fi
[ -x "$VM" ] || die "dalvikvm not executable: $VM"
[ -d "$IMGDIR" ] || die "boot image dir not found: $IMGDIR"
[ -f "$DEX" ] || die "dex not found: $DEX"
IMAGE_FILES="boot.art boot.oat boot.vdex
boot-core-libart.art boot-core-libart.oat boot-core-libart.vdex
boot-core-icu4j.art boot-core-icu4j.oat boot-core-icu4j.vdex
boot-framework.art boot-framework.oat boot-framework.vdex
boot-gesher-app.art boot-gesher-app.oat boot-gesher-app.vdex"
for f in $IMAGE_FILES; do
  [ -f "$IMGDIR/$f" ] || die "missing $IMGDIR/$f"
done

sha256_of() {
  if command -v shasum >/dev/null 2>&1; then shasum -a 256 "$1" | cut -d' ' -f1
  else sha256sum "$1" | cut -d' ' -f1; fi
}
size_of() { wc -c <"$1" | tr -d ' '; }

# 1. Manifest check: catches a truncated/corrupted download before running.
# The manifest is the only byte-integrity evidence for the artifact, so its
# absence fails the run rather than skipping the check, and it must cover
# every image file.
if [ ! -f "$IMGDIR/MANIFEST.txt" ]; then
  echo "RESULT: FAIL (no MANIFEST.txt in $IMGDIR; artifact integrity cannot be verified)"
  exit 1
fi
echo "== manifest =="
grep -E '^(art_tag|art_patch_count|gesher_commit|instruction_set) ' "$IMGDIR/MANIFEST.txt"
bad=0
seen=" "
while read -r sum size name; do
  case $sum in instruction_set|art_tag|art_patch_count|gesher_commit) continue ;; esac
  seen="$seen$name "
  [ -f "$IMGDIR/$name" ] || { echo "FAIL: manifest lists $name but it is missing"; bad=1; continue; }
  [ "$(size_of "$IMGDIR/$name")" = "$size" ] || { echo "FAIL: size mismatch for $name"; bad=1; }
  [ "$(sha256_of "$IMGDIR/$name")" = "$sum" ] || { echo "FAIL: sha256 mismatch for $name (corrupt download?)"; bad=1; }
done <"$IMGDIR/MANIFEST.txt"
for f in $IMAGE_FILES; do
  case $seen in *" $f "*) ;; *) echo "FAIL: MANIFEST.txt does not list $f"; bad=1 ;; esac
done
if [ "$bad" -ne 0 ]; then echo "RESULT: FAIL (artifact does not match its manifest)"; exit 1; fi
echo "manifest OK"

# 2. Run dalvikvm on the image.
args=()
[ -n "$BCP" ] && args+=("-Xbootclasspath:$BCP")
args+=("-Ximage:$IMGDIR/boot.art" -Xint -Xusejit:false -cp "$DEX" "$CLASS")

OUT=$(mktemp "${TMPDIR:-/tmp}/verify-boot-image.XXXXXX") || die "mktemp failed"
trap 'rm -f "$OUT"' EXIT

# Require the image to load: without this the runtime falls back to
# imageless running on a load failure and still prints the marker.
export GESHER_REQUIRE_BOOT_IMAGE=1

echo "== run: $VM ${args[*]} =="
run_with_timeout() {
  "$@" >"$OUT" 2>&1 &
  local pid=$! waited=0
  while kill -0 "$pid" 2>/dev/null; do
    if [ "$waited" -ge "$TIMEOUT" ]; then
      kill -9 "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
      return 124
    fi
    sleep 1; waited=$((waited + 1))
  done
  wait "$pid"
}
run_with_timeout "$VM" "${args[@]}"
CODE=$?
cat "$OUT"
echo "== exit code: $CODE =="

# 3. Failure signatures -> likely causes.
FAILED=0
sig() { # pattern, name, cause
  if grep -q -E "$1" "$OUT"; then
    FAILED=1
    echo "SIGNATURE: $2"
    echo "  likely cause: $3"
  fi
}
sig 'Invalid oat header' '"Invalid oat header"' \
  "oat/art built for 4K pages (artifact not 16K-aligned, i.e. not cross-generated with the page-size-agnostic dex2oat), or boot image / runtime checksum or config mismatch (image from a different ART tag or patch count: compare MANIFEST.txt with the runtime build); also a truncated download."
sig 'image reservation|Failed to reserve|Could not reserve|reserv(e|ation).*(fail|image)' 'image reservation failure' \
  "the runtime could not reserve the image address range: B1 (low-4GiB heap/__PAGEZERO-sized reservation) not applied or not linked into this dalvikvm, or ASLR/other mappings occupy the requested boot image base; check the runtime was built with the B1 patch and is arm64 (not Rosetta)."
sig 'Failed to map ELF file segment' '"Failed to map ELF file segment"' \
  "the .oat segments are not 16K-page aligned (4K-aligned artifact), or the file was truncated; regenerate the image in boot-image.yml (arm64 step) and check the manifest sizes."
sig 'Check failed|Aborting|Fatal signal|SIGSEGV|SIGABRT|SIGBUS' 'runtime abort' \
  "ART aborted; inspect the log above (first 'Check failed' line is the cause)."

if [ "$CODE" -eq 124 ]; then
  echo "RESULT: FAIL (timed out after ${TIMEOUT}s)"; exit 1
fi
if [ "$FAILED" -ne 0 ]; then
  echo "RESULT: FAIL (see signatures above)"; exit 1
fi
if [ "$CODE" -ne 0 ]; then
  echo "RESULT: FAIL (dalvikvm exit $CODE, no known signature)"; exit 1
fi
if ! grep -q -F -- "$MARKER" "$OUT"; then
  echo "RESULT: FAIL (exited 0 but success marker \"$MARKER\" not printed)"; exit 1
fi
if ! grep -q -F -- "gesher: boot image loaded" "$OUT"; then
  echo "RESULT: FAIL (exited 0 and printed the marker, but no \"gesher: boot image loaded\" line: the image did not load)"; exit 1
fi
echo "RESULT: PASS"
exit 0
