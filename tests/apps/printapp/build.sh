#!/usr/bin/env bash
# Build printapp.apk (tests/apps/printapp) with the lifecycle app's build script.
#
#   tests/apps/printapp/build.sh <out-dir> --framework-res <framework-res.apk> \
#       --framework-classes <dir|jar> [--core-classes <dir>]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
APP_DIR=$here exec bash "$here/../lifecycle/build.sh" "$@"
