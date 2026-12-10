#!/bin/sh
set -eu

name=$1
shift
parent=$(cd "${TMPDIR:-/tmp}" && pwd -P)
root=$(mktemp -d "$parent/cxx-ctest-$name.XXXXXX")

# Leave the workspace before removing it, even when the test fails.
cleanup() {
    cd /
    rm -rf -- "$root"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

mkdir "$root/workspace" "$root/tmp"
export TMPDIR="$root/tmp"
export XDG_CACHE_HOME="$root/cache"
export XDG_CONFIG_HOME="$root/config"
export XDG_DATA_HOME="$root/data"
export XDG_DATA_DIRS="$root/system-data"
cd "$root/workspace"
"$@"
