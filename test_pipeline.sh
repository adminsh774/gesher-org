#!/bin/bash
set -euo pipefail
sync_line() {
  set -f
  set -- $1
  set +f
  echo "ARGS: $*"
}
export -f sync_line
# Simulate the patched pipeline over the real lock file (125 lines).
grep -vE '^[[:space:]]*(#|$|tag )' aosp.lock | tr '\n' '\0' | xargs -0 -n 1 -P 4 bash -c 'sync_line "$1"' _ > /tmp/fetch-test/out.txt
echo "lines: $(wc -l < /tmp/fetch-test/out.txt)"
# Check the longest line (frameworks/base, 1018 bytes) survived intact.
grep -c "frameworks/base" /tmp/fetch-test/out.txt
# Check a sparse pattern with a glob char was not expanded.
grep -F "*.bp" /tmp/fetch-test/out.txt | head -2 || echo "no *.bp in lock (fine)"
