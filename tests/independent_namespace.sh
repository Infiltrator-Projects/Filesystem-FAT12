#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run the same corrupted disposable images through both independent checkers.
set -euo pipefail
export LC_ALL=C
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
native=0
"$3" "$1" "$2" namespace-audit "$work" || native=$?
count=0
oracle_fail=0
for image in "$work"/*.img; do
  [[ -f "$image" ]] || exit 1
  [[ "$(basename "$image")" == repaired-* ]] && continue
  before=$(sha256sum "$image")
  rc=0
  fsck.fat -n "$image" > "$image.log" 2>&1 || rc=$?
  printf '\nCanonical checker: %s (status %s)\n' "$(basename "$image")" "$rc"
  cat "$image.log"
  # Some VFAT diagnostics are deliberately nonfatal in dosfstools -n.
  # Require the specific independent diagnosis, never merely a nonzero exit.
  case "$(basename "$image")" in
    duplicate-short-name.img) expected='Duplicate directory entry' ;;
    illegal-short-name.img) expected='Bad short file name' ;;
    lfn-checksum.img) expected='Checksum in long filename part wrong|Wrong checksum for long file name' ;;
    orphan-lfn.img) expected='Orphaned long file name|Unfinished long file name|Long filename fragment' ;;
    wrong-dot.img) expected="Invalid '\.' entry|Expected a valid '\.' entry" ;;
    wrong-dotdot.img) expected="Invalid '\.\.' entry|Expected a valid '\.\.' entry" ;;
    label-conflict.img) expected='label.*root directory.*label.*boot sector.*different' ;;
    directory-size.img) expected='Directory has non-zero size' ;;
    missing-root-label.img) expected='no volume label in root directory' ;;
    lfn-reserved.img) expected='Reserved field in VFAT long filename slot is not 0' ;;
    lfn-start-cluster.img) expected='Start cluster field in VFAT long filename slot is not 0' ;;
    primary-fat-header.img) expected='FATs differ|FAT.*corrupt|FAT.*invalid|FAT.*media' ;;
    invalid-root-label.img) expected='Volume label.*not valid' ;;
    *) exit 1 ;;
  esac
  if [[ "$rc" != 0 && "$rc" != 1 ]] || ! grep -Ei "$expected" "$image.log" ||
     [[ "$(sha256sum "$image")" != "$before" ]]; then
    echo "ORACLE FAILURE: fixture not diagnosed or read-only checker changed it" >&2
    oracle_fail=1
  fi
  count=$((count+1))
done
[[ "$count" == 13 && "$oracle_fail" == 0 ]] || exit 1
if [[ "$native" == 0 ]]; then
  repaired_count=0
  for image in "$work"/repaired-*.img; do
    [[ -f "$image" ]] || exit 1
    before=$(sha256sum "$image")
    fsck.fat -n "$image"
    [[ "$(sha256sum "$image")" == "$before" ]]
    repaired_count=$((repaired_count+1))
  done
  [[ "$repaired_count" == 13 ]]
fi
exit "$native"
