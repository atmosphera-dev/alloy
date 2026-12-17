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
log="$fixture/test.log"
trap 'rm -f -- "$fixture/renderD128" "$fixture/renderD129" "$log"; rmdir -- "$fixture/dev" "$fixture"' EXIT
chmod 755 "$fixture"
mkdir -- "$fixture/dev"
sudo -n mknod -m 666 "$fixture/renderD128" c 226 128
sudo -n mknod -m 666 "$fixture/renderD129" c 226 129
status=0
sudo -n unshare --mount --propagation private bash -eu -c '
  private_dev_view() {
    local private_dev=$1 entry target
    mount -t tmpfs -o mode=0755,nosuid tmpfs "$private_dev"
    for entry in /dev/{null,zero,full,random,urandom,tty,ptmx,fd,stdin,stdout,stderr,shm,pts}; do
      target="$private_dev/${entry##*/}"
      if [[ -L $entry ]]; then
        cp -P -- "$entry" "$target"
      elif [[ -c $entry ]]; then
        touch -- "$target"
        mount --bind "$entry" "$target"
      elif [[ -d $entry ]]; then
        mkdir -- "$target"
        mount --bind "$entry" "$target"
      fi
    done
    mkdir -- "$private_dev/dri"
    mount --move "$private_dev" /dev
  }

  if [[ ! -e /dev/dri && ! -L /dev/dri ]]; then
    private_dev_view "$1/dev"
  fi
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
# Accept the single-process gtest receipt and Chromium's normal launcher receipt.
grep -Eq '^\[( +OK +|[0-9]+/[0-9]+)\] LinuxLockTest\.SelectedRenderGrantDoesNotAuthorizeOtherNodesOrDiskWrites \([0-9]+ ms\)$' "$log"
