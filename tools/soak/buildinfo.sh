#!/bin/sh
# Writes BUILDINFO for a binary that `make release` has just built from
# scratch in its own tree (S10.4). Called by the Makefile:
#
#   buildinfo.sh --state                       (prints the tree-state hash)
#   buildinfo.sh BINARY CC "CFLAGS" STATE_BEFORE_BUILD > BUILDINFO
#
# The tree state covers tracked changes anywhere plus untracked files under
# src/, include/ and the Makefile (the build compiles every src/*.c). If the
# tree was dirty, or changed between the state taken before the build and
# the end of the build, BUILDINFO says dirty=1 and the soak runner refuses a
# graded run. The binary hash ties BUILDINFO to exactly this binary: a later
# rebuild changes the hash and the runner refuses the stale BUILDINFO.
set -eu
tree_state() {
    { git status --porcelain --untracked-files=no
      git status --porcelain --untracked-files=all -- src include Makefile; } | sort -u
}
if [ "${1:-}" = "--state" ]; then
    tree_state | sha256sum | cut -d' ' -f1
    exit 0
fi
[ "$#" -eq 4 ] || { echo "usage: buildinfo.sh BINARY CC CFLAGS STATE" >&2; exit 2; }
bin=$1 cc=$2 cflags=$3 before=$4
[ -x "$bin" ] || { echo "buildinfo: no binary $bin" >&2; exit 2; }
commit=$(git rev-parse HEAD)
porcelain=$(tree_state)
after=$(tree_state | sha256sum | cut -d' ' -f1)
dirty=0
[ -z "$porcelain" ] || dirty=1
[ "$before" = "$after" ] || dirty=1
echo "format=openchair-buildinfo-1"
echo "commit=$commit"
echo "dirty=$dirty"
echo "describe=$(git describe --always --dirty --tags 2>/dev/null || echo "$commit")"
echo "compiler=$($cc --version | head -n 1)"
echo "cflags=$cflags"
echo "machine=$(uname -m)"
echo "kernel=$(uname -r)"
echo "built_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
echo "binary=$(realpath "$bin")"
echo "binary_sha256=$(sha256sum "$bin" | cut -d' ' -f1)"
echo "binary_bytes=$(wc -c < "$bin" | tr -d ' ')"
