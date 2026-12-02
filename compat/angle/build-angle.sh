#!/usr/bin/env bash
# Builds ANGLE's libEGL.dylib and libGLESv2.dylib (Metal backend, macOS arm64)
# from source with ANGLE's own GN build. This is the bash twin of
# build-angle.ps1 (the Windows/Direct3D 11 build): the same pinned depot_tools,
# the same shallow gclient sync without what the two libraries do not need, the
# same Gesher patch loop, Chromium's clang. See docs/angle.md.
#
#   bash compat/angle/build-angle.sh --commit <angle sha> --depot-tools <sha> \
#        --work <dir> --out <dir> [--dry-run]
#
# <out> gets lib/ (the dylibs), include/ (EGL, GLES, KHR headers), NOTICES.txt
# and ANGLE_COMMIT.txt. Unlike the Windows layout there is no bin/ and no
# import library: a dylib is both what the linker reads and what is loaded.
#
# --dry-run prints every command the build would run (and the files it would
# write) without executing any of them: nothing is fetched, created or changed.
#
# Differences from build-angle.ps1 that cannot be mirrored (flagged, not
# approximated):
#   * gesher_d3d11_context.cpp (the private D3D11 fence dispatch, injected into
#     libGLESv2 in the ps1) is Direct3D 11 specific and is NOT built here. The
#     Metal fence/event adapter is Phase 3 slice 3 (MTLSharedEvent).
#   * rc.exe, DEPOT_TOOLS_WIN_TOOLCHAIN and win_tools.bat are Windows only.
#     depot_tools bootstraps its own CIPD python on the first gclient run.
#   * gn/ninja come from DEPS (buildtools/mac/gn, third_party/ninja); the
#     Xcode SDK is the runner's (xcrun), not a hermetic package.
set -euo pipefail

usage() {
  sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//'
  exit "${1:-2}"
}

commit='' depot_tools_sha='' work='' out='' dry_run=0
while [ $# -gt 0 ]; do
  case "$1" in
    --commit) commit=${2:?--commit needs a value}; shift 2 ;;
    --depot-tools) depot_tools_sha=${2:?--depot-tools needs a value}; shift 2 ;;
    --work) work=${2:?--work needs a value}; shift 2 ;;
    --out) out=${2:?--out needs a value}; shift 2 ;;
    --dry-run) dry_run=1; shift ;;
    -h | --help) usage 0 ;;
    *) echo "unknown argument: $1" >&2; usage ;;
  esac
done
for v in commit depot_tools_sha work out; do
  [ -n "${!v}" ] || { echo "missing --${v//_/-}" >&2; usage; }
done

# The script changes directory into the ANGLE checkout: make the paths absolute.
case "$work" in /*) ;; *) work="$PWD/$work" ;; esac
case "$out" in /*) ;; *) out="$PWD/$out" ;; esac

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
googlesource='https://chromium.googlesource.com'
dt="$work/depot_tools"
src="$work/angle"
build_dir=out/Release
targets=(libEGL libGLESv2)

# Runs a command, or only prints it in --dry-run.
run() {
  if [ "$dry_run" = 1 ]; then
    printf '+'
    printf ' %q' "$@"
    printf '\n'
  else
    "$@"
  fi
}

# Prints (dry run) or performs (real run) "write stdin to a file".
write_file() {
  local path=$1
  if [ "$dry_run" = 1 ]; then
    printf '+ write %s:\n' "$path"
    sed 's/^/|  /'
  else
    mkdir -p "$(dirname "$path")"
    cat >"$path"
  fi
}

# googlesource answers bursts with HTTP 429: retry with growing pauses.
retry() {
  if [ "$dry_run" = 1 ]; then
    printf '+ retry(5 tries, 60 s * n pause):'
    printf ' %q' "$@"
    printf '\n'
    return 0
  fi
  local i
  for i in 1 2 3 4 5; do
    if "$@"; then return 0; fi
    if [ "$i" = 5 ]; then return 1; fi
    echo "::warning::attempt $i failed; retrying in $((60 * i)) s"
    sleep $((60 * i))
  done
}

step() {
  echo "::endgroup::"
  echo "::group::$1 ($(date +%H:%M:%S))"
}

# A shallow checkout of one commit.
fetch() {
  local url=$1 sha=$2 dir=$3
  if [ "$dry_run" = 1 ] || [ ! -e "$dir/.git" ]; then
    run git init -q "$dir"
    run git -C "$dir" remote add origin "$url"
  fi
  retry run git -C "$dir" fetch -q --depth 1 origin "$sha"
  run git -C "$dir" checkout -q --force FETCH_HEAD
}

if [ "$dry_run" != 1 ]; then
  [ "$(uname -s)" = Darwin ] || { echo "build-angle.sh builds for macOS; use --dry-run elsewhere" >&2; exit 1; }
  [ "$(uname -m)" = arm64 ] || echo "::warning::host is $(uname -m), not arm64; the target is still arm64 (cross build)"
fi
echo "::group::Plan"
echo "commit=$commit depot_tools=$depot_tools_sha work=$work out=$out dry_run=$dry_run"

step 'Machine'
run df -h "$(dirname "$work")"
run git config --global core.autocrlf false
run mkdir -p "$work"

step "depot_tools at $depot_tools_sha"
fetch "$googlesource/chromium/tools/depot_tools.git" "$depot_tools_sha" "$dt"
export DEPOT_TOOLS_UPDATE=0     # stay at the pinned commit
export DEPOT_TOOLS_METRICS=0
export GCLIENT_SUPPRESS_GIT_VERSION_WARNING=1
export PATH="$dt:$PATH"

step "ANGLE at $commit"
fetch "$googlesource/angle/angle.git" "$commit" "$src"

# The checkout is the (unmanaged) solution, as ANGLE's scripts/bootstrap.py
# sets it up. custom_deps drops what libEGL/libGLESv2 with only the Metal
# backend never reach: test suites and their data, other backends (Vulkan,
# SwiftShader, Dawn, OpenCL), LLVM, Rust crates, Android/perf tooling. The list
# is the Windows one, minus the Windows-only goldctl and plus the macOS ones.
# UNVERIFIED on a Mac: whether every entry is still safe to drop for the macOS
# configuration (the first CI run of this script is the test).
skip=(
  third_party/llvm/src third_party/VK-GL-CTS/src third_party/dawn
  third_party/SwiftShader third_party/catapult third_party/OpenCL-CTS/src
  third_party/OpenCL-Docs/src third_party/OpenCL-ICD-Loader/src
  third_party/vulkan-validation-layers/src third_party/lunarg-vulkantools/src
  third_party/vulkan-tools/src third_party/vulkan-loader/src
  third_party/clspv/src third_party/glmark2/src third_party/cherry
  third_party/rust third_party/protobuf third_party/libjpeg_turbo
  third_party/libpng/src third_party/nasm third_party/libdrm/src
  third_party/OpenGL-Registry/src third_party/EGL-Registry/src
  third_party/clang-format/script third_party/siso/cipd
  third_party/Python-Markdown buildtools/reclient tools/perf
  tools/md_browser tools/memory tools/mb tools/valgrind
  tools/skia_goldctl/mac_amd64 tools/skia_goldctl/mac_arm64
)
{
  printf 'solutions = [\n  {\n    "name": ".",\n    "url": "%s/angle/angle.git",\n' "$googlesource"
  printf '    "deps_file": "DEPS",\n    "managed": False,\n    "custom_deps": {\n'
  for d in "${skip[@]}"; do printf '      "%s": None,\n' "$d"; done
  printf '    },\n    "custom_vars": {},\n  },\n]\n'
} | write_file "$src/.gclient"

if [ "$dry_run" = 1 ]; then
  echo "+ cd $src"
else
  cd "$src"
fi
# In a dry run nothing exists, so the commands below are printed as plain
# strings relative to $src.

step 'gclient sync (shallow, no hooks)'
retry run gclient sync --nohooks --no-history --shallow --jobs 8
if [ "$dry_run" != 1 ] && [ ! -f build/config/gclient_args.gni ]; then
  echo 'gclient did not write build/config/gclient_args.gni' >&2
  exit 1
fi

# The hooks the build needs, from DEPS (the rest download test tools,
# sysroots, Rust and Google's Visual Studio package). The mac gn and ninja
# binaries are CIPD deps that gclient sync already fetched.
step 'Hooks: clang, LASTCHANGE'
retry run python3 tools/clang/scripts/update.py
run python3 build/util/lastchange.py -o build/util/LASTCHANGE

# ANGLE's mac link rules (build/toolchain/apple/toolchain.gni) call the tools
# next to Chromium's clang by absolute path: llvm-otool, llvm-nm, llvm-strip,
# llvm-install-name-tool, llvm-ar. The clang package from update.py does not
# always carry every one (run 46808676335: FileNotFoundError for llvm-otool in
# linker_driver.py at SOLINK libGLESv2.dylib). Detect what is missing in that
# directory and provide it, never a versioned path: first an llvm-objdump /
# llvm-objcopy symlink (llvm-otool and llvm-strip are those binaries under
# another name; they pick their mode from argv[0]), else a wrapper that runs
# the runner's Xcode tool through xcrun.
ensure_llvm_tool() {
  local name=$1 xcrun_name=$2 alias_of=$3
  local bin="$src/third_party/llvm-build/Release+Asserts/bin"
  if [ "$dry_run" = 1 ]; then
    echo "+ ensure $bin/$name (else symlink to $alias_of, else xcrun $xcrun_name wrapper)"
    return 0
  fi
  [ -d "$bin" ] || { echo "no clang directory at $bin" >&2; exit 1; }
  if [ -x "$bin/$name" ] && [ -e "$(readlink -f "$bin/$name" 2>/dev/null || echo "$bin/$name")" ]; then
    echo "$name: present in the clang package"
  elif [ -n "$alias_of" ] && [ -x "$bin/$alias_of" ]; then
    ln -sf "$alias_of" "$bin/$name"
    echo "$name: symlink to $alias_of"
  else
    xcrun --find "$xcrun_name" >/dev/null || { echo "$name: no $xcrun_name from xcrun either" >&2; exit 1; }
    printf '#!/bin/sh\nexec xcrun %s "$@"\n' "$xcrun_name" >"$bin/$name"
    chmod +x "$bin/$name"
    echo "$name: wrapper around 'xcrun $xcrun_name' ($(xcrun --find "$xcrun_name"))"
  fi
}

step 'Toolchain: llvm-* tools the link rules call'
ensure_llvm_tool llvm-otool otool llvm-objdump
ensure_llvm_tool llvm-nm nm ''
ensure_llvm_tool llvm-strip strip llvm-objcopy
ensure_llvm_tool llvm-install-name-tool install_name_tool llvm-objcopy
ensure_llvm_tool llvm-ar ar ''

# Gesher's fixes to ANGLE's own source (compat/angle/patches), in name order.
# Fetch checked the commit out with --force, so the tree is pristine; a patch
# that does not apply exactly fails the build rather than producing libraries
# without it. 0001 patches the frontend (src/libGLESv2/egl_stubs.cpp), which is
# backend independent. A patch that targets a D3D11-only file would have to be
# split by backend; none does today.
step 'Gesher patches'
patches=()
while IFS= read -r p; do patches+=("$p"); done < <(find "$script_dir/patches" -maxdepth 1 -name '*.patch' | LC_ALL=C sort)
[ "${#patches[@]}" -gt 0 ] || { echo 'no patches in compat/angle/patches' >&2; exit 1; }
for p in "${patches[@]}"; do
  if ! run git apply --check "$p"; then echo "ANGLE patch $(basename "$p") does not apply to $commit" >&2; exit 1; fi
  run git apply "$p"
  echo "applied $(basename "$p")"
done
run git diff --stat

step 'gn gen'
# gesher_d3d11_context.cpp is intentionally not injected: see the header.
run mkdir -p "$build_dir"
run cp "$script_dir/args-mac.gn" "$build_dir/args.gn"
run buildtools/mac/gn gen "$build_dir"
run buildtools/mac/gn args "$build_dir" --list --short --overrides-only

step 'ninja libEGL libGLESv2'
start=$(date +%s)
run third_party/ninja/ninja -C "$build_dir" "${targets[@]}"
echo "built in $((($(date +%s) - start) / 60)) min"

step "Collect into $out"
run mkdir -p "$out/lib" "$out/include"
for n in "${targets[@]}"; do
  run cp "$build_dir/$n.dylib" "$out/lib/"
done
for d in EGL GLES GLES2 GLES3 KHR; do
  run cp -R "include/$d" "$out/include/"
done
printf '%s\n' "$commit" | write_file "$out/ANGLE_COMMIT.txt"
# Which load commands the dylibs carry: @rpath/install-name problems show here.
for n in "${targets[@]}"; do
  run otool -L "$out/lib/$n.dylib"
  run lipo -archs "$out/lib/$n.dylib"
done

# NOTICES.txt: ANGLE's BSD license, then the licenses of third-party code in
# the libraries: ANGLE's own src/**/third_party (without what only tests, the
# Vulkan backend or Linux use), zlib, abseil, and Chromium's libc++ and
# libc++abi, which the libraries link statically.
if [ "$dry_run" = 1 ]; then
  echo "+ write $out/NOTICES.txt: header + LICENSE + src/**/third_party/LICENSE*|COPYING* (excluding tests|vulkan|libXNVCtrl|volk)"
  echo "+   + third_party/{zlib/LICENSE,abseil-cpp/LICENSE,libc++/src/LICENSE.TXT,libc++abi/src/LICENSE.TXT}"
else
  licenses=(LICENSE)
  while IFS= read -r l; do licenses+=("$l"); done < <(
    find src \( -name 'LICENSE*' -o -name 'COPYING*' \) -type f -path '*/third_party/*' |
      grep -Ev '/(tests|vulkan|libXNVCtrl|volk)/' | LC_ALL=C sort)
  licenses+=(third_party/zlib/LICENSE third_party/abseil-cpp/LICENSE
    third_party/libc++/src/LICENSE.TXT third_party/libc++abi/src/LICENSE.TXT)
  {
    echo "libEGL.dylib and libGLESv2.dylib are ANGLE (https://chromium.googlesource.com/angle/angle),"
    echo "built from commit $commit (Metal backend) with Gesher's fixes to ANGLE's source"
    echo "(under ANGLE's license):"
    for p in "${patches[@]}"; do echo "  compat/angle/patches/$(basename "$p")"; done
    echo "ANGLE uses the BSD license below. Third-party code linked into the"
    echo "libraries follows with its own license."
    echo
    for l in "${licenses[@]}"; do
      if [ ! -f "$l" ]; then echo "::warning::no $l" >&2; continue; fi
      printf '=%.0s' $(seq 78); echo
      echo "ANGLE $commit -- $l"
      printf '=%.0s' $(seq 78); echo
      cat "$l"
      echo
    done
  } >"$out/NOTICES.txt"
  find "$out" -type f -exec ls -l {} +
fi
echo "::endgroup::"
