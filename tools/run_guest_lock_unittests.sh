#!/bin/bash
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
set -euo pipefail

# The normal lock suite includes a positive render-inode test. Supply both
# inodes in a private mount namespace, never alter the guest's real devices.
if (( $# < 1 )) || [[ -z ${TMPDIR:-} ]]; then
  printf 'Usage: TMPDIR=<disk scratch> %s <alloy_guest_lock_unittests> [flags...]\n' "$0" >&2
  exit 2
fi
binary=$(realpath -- "$1")
shift
launch=()
if [[ ${1:-} == --launch ]]; then
  shift
  launch=("$1" "$2" "$3") # Driver, output, evidence.
  shift 3
fi
fixture=$(mktemp -d -- "$TMPDIR/lock-render-nodes.XXXXXXXX")
trap 'rm -f -- "$fixture/renderD128" "$fixture/renderD129"; rmdir -- "$fixture"' EXIT
chmod 755 "$fixture"
sudo -n mknod -m 666 "$fixture/renderD128" c 226 128
sudo -n mknod -m 666 "$fixture/renderD129" c 226 129
log="$fixture/test.log"
trap 'rm -f -- "$fixture/renderD128" "$fixture/renderD129" "$log"; rmdir -- "$fixture"' EXIT
status=0
sudo -n unshare --mount --propagation private bash -eu -c '
  mount --bind "$1" /dev/dri
  export TMPDIR="$2"
  runner=$3
  shift 3
  if [[ $1 == --launch ]]; then
    runuser --preserve-environment -u "$runner" -- python3 -B "$2" --fixture-out "$3" --evidence "$4"
    shift 4
  fi
  exec runuser --preserve-environment -u "$runner" -- "$@"
' bash "$fixture" "$TMPDIR" "$(id -un)" ${launch:+--launch} "${launch[@]}" "$binary" "$@" > "$log" 2>&1 || status=$?
cat "$log"
(( status == 0 )) || exit "$status"
grep -Eq '^\[ +OK +\] LinuxLockTest\.SelectedRenderGrantDoesNotAuthorizeOtherNodesOrDiskWrites \([0-9]+ ms\)$' "$log"
