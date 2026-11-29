#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# External implementations are oracles only: never linked into the provider.
set -euo pipefail
module=$(realpath "$1")
width="$2"
exe=$(realpath "$3")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
printf 'canonical external payload\n' > incoming
printf 'native Common V2 payload\n' > outgoing
if [[ "$width" == 12 ]]; then size=1474560; else size=16777216; fi
truncate -s "$size" foreign.img
mkfs.fat -F "$width" foreign.img
mcopy -i foreign.img incoming '::/Foreign long name.txt'
"$exe" "$module" "$width" foreign foreign.img
fsck.fat -n foreign.img
mcopy -i foreign.img '::/Renamed foreign.txt' foreign-read
mcopy -i foreign.img '::/Native long name.txt' native-read
cmp incoming foreign-read
cmp outgoing native-read
"$exe" "$module" "$width" native native.img
fsck.fat -n native.img
mcopy -i native.img '::/Native long name.txt' native-created
cmp outgoing native-created
truncate -s "$size" graph.img
mkfs.fat -F "$width" graph.img
"$exe" "$module" "$width" orphan-graph graph.img
fsck.fat -n graph.img
echo "INDEPENDENT DOSFSTOOLS AND MTOOLS INTERCHANGE PASS"
