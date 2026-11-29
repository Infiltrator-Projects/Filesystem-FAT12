#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run the same corrupted disposable images through both independent checkers.
set -euo pipefail
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
native=0
"$3" "$1" "$2" namespace-audit "$work" || native=$?
count=0
for image in "$work"/*.img; do
  [[ -f "$image" ]] || exit 1
  rc=0
  fsck.fat -n "$image" > "$image.log" 2>&1 || rc=$?
  printf '\nCanonical checker: %s (status %s)\n' "$(basename "$image")" "$rc"
  cat "$image.log"
  # A failing oracle or unexpectedly clean fixture is not a passing test.
  [[ "$rc" == 1 ]] || exit 1
  count=$((count+1))
done
[[ "$count" == 7 ]] || exit 1
exit "$native"
