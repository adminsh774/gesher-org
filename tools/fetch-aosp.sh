#!/usr/bin/env bash
# Fetch the AOSP projects listed in aosp.lock, shallow, at the pinned tag.
#
#   tools/fetch-aosp.sh [dest]     (default: $AOSP_DIR or third_party/aosp)
#
# Patches in patches/<project>/*.patch are applied in order after checkout.
# Re-running is cheap: projects already at the pinned tag with the same
# patches are skipped; a patch change resets the checkout and re-applies.
# Projects are fetched $FETCH_JOBS at a time (default 8).
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
dest=${1:-${AOSP_DIR:-$root/third_party/aosp}}
lock=$root/aosp.lock
jobs=${FETCH_JOBS:-8}

tag=$(awk '$1 == "tag" { print $2 }' "$lock")
mkdir -p "$dest"

retry_git_transport() {
  # Git uses exit 128 for both HTTP failures and permanent errors such as a
  # missing ref. Identify only the transient HTTP diagnostics.
  local attempt status output delay http_status
  local transient='(The requested URL returned error: |RPC failed; HTTP )(429|502|503|504)([^0-9]|$)'
  for attempt in 1 2 3; do
    if output=$(LC_ALL=C "$@" 2>&1); then
      if [[ -n $output ]]; then printf '%s\n' "$output"; fi
      return 0
    else
      status=$?
    fi
    printf '%s\n' "$output" >&2
    if ((attempt < 3)) && [[ $output =~ $transient ]]; then
      http_status=${BASH_REMATCH[2]}
      if [[ $http_status == 429 ]]; then
        delay=$((30 * attempt + RANDOM % 10))
      else
        delay=$((5 * attempt + RANDOM % 5))
      fi
      printf 'AOSP Git HTTP %s, retrying in %ss (attempt %s of 3)\n' \
        "$http_status" "$delay" "$((attempt + 1))" >&2
      sleep "$delay"
    else
      return "$status"
    fi
  done
}

clone() {  # clone <repository> <dir> [sparse dirs...]
  local url=https://android.googlesource.com/$1 dir=$2
  shift 2
  # Keep LF endings everywhere: AOSP generators parse sources with regexes.
  local git=(git -c advice.detachedHead=false -c core.autocrlf=false)
  if (($#)); then
    # Non-cone patterns, so single files can be listed too. protectNTFS is off
    # because some AOSP projects (libcore) have paths Windows cannot hold;
    # those paths are outside the sparse set and never written to disk.
    retry_git_transport "${git[@]}" -c core.protectNTFS=false clone -q --depth 1 --filter=blob:none --no-checkout --branch "$tag" "$url" "$dir"
    git -C "$dir" config core.protectNTFS false
    # Updating a sparse worktree can fetch missing blobs from the same remote.
    retry_git_transport git -C "$dir" sparse-checkout set --no-cone "$@"
    retry_git_transport git -C "$dir" read-tree -mu HEAD
  else
    retry_git_transport "${git[@]}" clone -q --depth 1 --branch "$tag" "$url" "$dir"
  fi
}

sync_line() {  # sync_line "<entry> [sparse dirs...]"  (one aosp.lock line)
  # Split on whitespace without globbing (sparse patterns such as *.bp).
  set -f
  # shellcheck disable=SC2086
  set -- $1
  set +f
  sync_project "$@"
}

sync_project() {  # sync_project <entry> [sparse dirs...]
  set -euo pipefail
  # <path>[=<repository>]; the repository defaults to platform/<path>.
  local entry=$1
  shift
  local sparse="$*"
  local project=${entry%%=*}
  local repo=platform/$project
  [[ $entry == *=* ]] && repo=${entry#*=}
  local dir=$dest/$project
  local stamp=$dir/.gesher-tag
  local patches=("$root/patches/$project"/*.patch)
  [[ -e ${patches[0]} ]] || patches=()
  # bash 3.2 (macOS /bin/bash) treats "${empty[@]}" as unbound under set -u;
  # the ${a[@]+"${a[@]}"} form expands to nothing there and works everywhere.
  local want have
  want="$tag $({ echo "$sparse"; cat ${patches[@]+"${patches[@]}"} /dev/null; } | git hash-object --stdin)"
  have=$(cat "$stamp" 2>/dev/null || true)

  if [[ $have == "$want" ]]; then
    return 0
  elif [[ ${have%% *} == "$tag" && -z $sparse ]]; then
    echo "re-patching $project"
    git -C "$dir" reset -q --hard
    git -C "$dir" clean -qfdx -e .gesher-tag
  else
    echo "fetching $project @ $tag"
    rm -rf "$dir"
    # shellcheck disable=SC2086
    clone "$repo" "$dir" $sparse
  fi

  local patch
  for patch in ${patches[@]+"${patches[@]}"}; do
    echo "  applying ${patch#"$root"/}"
    git -C "$dir" apply --whitespace=nowarn "$patch"
  done
  echo "$want" > "$stamp"
}

export -f clone retry_git_transport sync_project sync_line
export root dest tag

# One NUL-terminated lock line per bash: portable across GNU and BSD xargs (no
# -d, and no -I: BSD xargs caps -I substitutions at 255 bytes and aborts).
grep -vE '^[[:space:]]*(#|$|tag )' "$lock" | tr '\n' '\0' \
  | xargs -0 -n 1 -P "$jobs" bash -c 'sync_line "$1"' _

echo "AOSP sources ready in $dest"
