#!/usr/bin/env bash
# Builds the two signed-build enforcement tests for arm64 macOS (unsigned):
#   $OUT/se-direct  tests/mac/signed_enforcement_test.cc + jit_toggle.cc
#                   (service level: direct mmap(MAP_JIT), self-armed)
#   $OUT/se-shim    tests/mac/signed_shim_test.cc over the real mman_darwin.cc
#                   + jit_toggle.cc (integration level: the shim route)
# Run from the repo root. The shim TU and the stubs use the production include
# flags (compat/posix/include first); the test TU uses the Darwin headers.
set -u
OUT="${OUT:-build/signed-enforcement}"
mkdir -p "$OUT/obj"
CXX="${CXX:-clang++}"
POSIX_FLAGS=(-std=gnu++20 -O1 -arch arm64 -I compat/posix/include -I compat/posix/src)
"$CXX" -std=gnu++17 -O1 -arch arm64 -Wall -Wextra -Werror -o "$OUT/se-direct" \
  tests/mac/signed_enforcement_test.cc compat/posix/src/darwin/jit_toggle.cc || exit 10
"$CXX" "${POSIX_FLAGS[@]}" -Wall -Wextra -Werror -c compat/posix/src/darwin/mman_darwin.cc -o "$OUT/obj/mman_darwin.o" || exit 13
"$CXX" "${POSIX_FLAGS[@]}" -Wall -Wextra -Wno-unused-private-field -c tests/mac/signed_shim_stubs.cc -o "$OUT/obj/signed_shim_stubs.o" || exit 14
"$CXX" -std=gnu++20 -O1 -arch arm64 -Wall -Wextra -Werror -c tests/mac/signed_shim_test.cc -o "$OUT/obj/signed_shim_test.o" || exit 15
"$CXX" -std=gnu++20 -O1 -arch arm64 -c compat/posix/src/darwin/jit_toggle.cc -o "$OUT/obj/jit_toggle.o" || exit 16
"$CXX" -arch arm64 -o "$OUT/se-shim" "$OUT/obj/signed_shim_test.o" "$OUT/obj/signed_shim_stubs.o" \
  "$OUT/obj/mman_darwin.o" "$OUT/obj/jit_toggle.o" || exit 17
echo "built $OUT/se-direct and $OUT/se-shim"
