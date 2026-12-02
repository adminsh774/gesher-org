#!/usr/bin/env bash
# Build, sign and run the signed-build enforcement test on a real arm64 Mac.
# Usage: tools/mac/run-signed-enforcement.sh [SIGN_IDENTITY]
#   SIGN_IDENTITY: "-" (ad-hoc, default) or a Developer ID / Apple Development
#   identity (security find-identity -v -p codesigning). Run from repo root.
set -u
ID="${1:--}"
OUT="${OUT:-build/signed-enforcement}"
mkdir -p "$OUT"
[ "$(uname -sm)" = "Darwin arm64" ] || { echo "SE-VERDICT: SKIP not Apple arm64"; exit 0; }
cat > "$OUT/entitlements.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>com.apple.security.cs.allow-jit</key><true/>
</dict></plist>
PLIST
clang++ -std=gnu++17 -O1 -arch arm64 -o "$OUT/se-entitled" \
  tests/mac/signed_enforcement_test.cc compat/posix/src/darwin/jit_toggle.cc || exit 10
cp "$OUT/se-entitled" "$OUT/se-unentitled"
codesign -f -s "$ID" --options runtime --entitlements "$OUT/entitlements.plist" "$OUT/se-entitled" || exit 11
codesign -f -s "$ID" --options runtime "$OUT/se-unentitled" || exit 12
echo "--- entitled: must list com.apple.security.cs.allow-jit ---"
codesign -d --entitlements - "$OUT/se-entitled" 2>&1 | grep -E "allow-jit|flags=" || echo "MISSING allow-jit"
echo "--- unentitled: must list no entitlements ---"
codesign -d --entitlements - "$OUT/se-unentitled" 2>&1 | grep -E "allow-jit" && echo "UNEXPECTED allow-jit"
codesign -dv "$OUT/se-entitled" 2>&1 | grep -E "flags=.*runtime" || echo "MISSING hardened runtime flag"
echo "=== control: unentitled binary ==="
"$OUT/se-unentitled" --expect-mmap-fail 2>&1 | tee "$OUT/control.log"; crc=${PIPESTATUS[0]}; echo "control exit: $crc (0 = refused, expected)"
echo "=== main: entitled binary ==="
"$OUT/se-entitled" 2>&1 | tee "$OUT/main.log"; rc=${PIPESTATUS[0]}
echo "main exit: $rc (0 ENFORCED, 1 F32-DEFECT, 2 NOT-ENFORCED, 3 ENV-BROKEN, 4 CONTROL-FAILED)"
grep -E "^SE-VERDICT" "$OUT/main.log"
if [ "$crc" -ne 0 ]; then exit 4; fi
exit "$rc"
