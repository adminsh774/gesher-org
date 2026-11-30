#!/usr/bin/env bash
# Installs ffmpeg on a hosted Ubuntu runner (see action.yml).
#
#   install.sh <package-dir>
#
# 1. <package-dir> holds .deb files restored from the Actions cache: install
#    them without a mirror. Only main saves that cache (from a verified
#    download), so the set is trusted as main's cache entry; it is not
#    re-verified against Ubuntu's Release files. An incomplete set fails
#    safely (unmet dependencies) and falls through.
# 2. Otherwise update only Ubuntu's sources and download ffmpeg's missing
#    packages into <package-dir> (signature and hash checked by apt), first
#    through the runner's configured mirror list, then through Canonical's
#    archive. Each attempt has its own bounds, so one unreachable mirror
#    cannot use up the job's time.
#
# Writes save=true to $GITHUB_OUTPUT when <package-dir> holds a freshly
# downloaded, installed set worth caching.
set -euo pipefail

debs=${1:?package directory}
output=${GITHUB_OUTPUT:-/dev/null}

if command -v ffmpeg > /dev/null 2>&1; then
  command -v ffmpeg
  exit 0
fi

apt_common=(-o DPkg::Lock::Timeout=60 -o APT::Sandbox::User=root)
# Ubuntu's own sources only; third-party repositories stay out of the update.
ubuntu_only=()
if [ -f /etc/apt/sources.list.d/ubuntu.sources ]; then
  ubuntu_only=(-o Dir::Etc::sourcelist=/etc/apt/sources.list.d/ubuntu.sources
    -o Dir::Etc::sourceparts=-)
fi
network=(-o Acquire::Retries=1 -o Acquire::http::Timeout=20 -o Acquire::https::Timeout=20)

shopt -s nullglob
cached=("$debs"/*.deb)
shopt -u nullglob
if [ "${#cached[@]}" -gt 0 ]; then
  echo "Installing ${#cached[@]} cached packages from $debs"
  if timeout --kill-after=5s 240s sudo apt-get "${apt_common[@]}" "${ubuntu_only[@]}" \
      -o Acquire::Retries=0 -o Acquire::http::Timeout=10 -o Acquire::https::Timeout=10 \
      install -y --no-install-recommends "${cached[@]}" \
    && command -v ffmpeg > /dev/null 2>&1; then
    command -v ffmpeg
    exit 0
  fi
  echo "::warning::Cached FFmpeg packages did not install; downloading from Ubuntu."
fi

# The runner's regional mirror first, then Canonical's archive.
mirror_list=/etc/apt/apt-mirrors.txt
security_list=/etc/apt/apt-mirrors-security.txt
use_canonical() {
  if [ -f "$mirror_list" ]; then
    printf '%s\n' 'https://archive.ubuntu.com/ubuntu/' | sudo tee "$mirror_list" > /dev/null
  fi
  if [ -f "$security_list" ]; then
    printf '%s\n' 'https://security.ubuntu.com/ubuntu/' | sudo tee "$security_list" > /dev/null
  fi
}

for attempt in regional canonical; do
  echo "::group::FFmpeg from Ubuntu ($attempt mirror)"
  if [ "$attempt" = canonical ]; then
    use_canonical
  fi
  # A bound may have stopped dpkg mid-install; finish it so apt can run.
  sudo dpkg --configure -a || true
  [ -f "$mirror_list" ] && cat "$mirror_list"
  sudo rm -rf "$debs"
  mkdir -p "$debs/partial"
  if timeout --kill-after=5s 120s sudo apt-get "${apt_common[@]}" "${ubuntu_only[@]}" "${network[@]}" \
        update --error-on=any -q \
     && timeout --kill-after=5s 300s sudo apt-get "${apt_common[@]}" "${ubuntu_only[@]}" "${network[@]}" \
        -o Dir::Cache::archives="$debs" install -y -q --download-only --no-install-recommends ffmpeg \
     && timeout --kill-after=5s 240s sudo apt-get "${apt_common[@]}" "${ubuntu_only[@]}" "${network[@]}" \
        -o Dir::Cache::archives="$debs" install -y --no-install-recommends ffmpeg \
     && command -v ffmpeg > /dev/null 2>&1; then
    echo "::endgroup::"
    sudo rm -rf "$debs/partial" "$debs/lock"
    sudo chown -R "$(id -u):$(id -g)" "$debs"
    echo "save=true" >> "$output"
    command -v ffmpeg
    exit 0
  fi
  echo "::endgroup::"
  echo "::warning::FFmpeg setup through the $attempt mirror failed."
done

echo "::error::FFmpeg could not be installed from the cache or any Ubuntu mirror."
exit 1
