#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Fresh bidirectional external oracle. No external tools in FAT*.so.
set -eu
width="$1"
q="$(realpath "$2")"
module="$(realpath "$3")"
mkdir -p build/new-exchange
cd build/new-exchange
size=1474560
[ "$width" = 12 ] || size=16777216
# 700 KiB crosses FAT12 packed entry sector boundaries on the floppy.
dd if=/dev/urandom of=original.bin bs=1024 count=700 status=none
"$q" "$module" "$width" produce native.img original.bin
fsck.fat -n native.img
mcopy -o -i native.img '::/Native long name.bin' extracted.bin
cmp original.bin extracted.bin
rm -f foreign.img
truncate -s "$size" foreign.img
mkfs.fat -F "$width" -n EXCHANGE foreign.img
# Two copies of 700 KiB plus metadata fit a conventional 1.44 MB floppy,
# but avoid a near-full geometry dependence by using 257 KiB for exchange.
dd if=original.bin of=foreign.bin bs=1024 count=257 status=none
mcopy -i foreign.img foreign.bin '::/Foreign long name.bin'
"$q" "$module" "$width" consume foreign.img foreign.bin
fsck.fat -n foreign.img
mcopy -o -i foreign.img '::/Native long name.bin' extracted.bin
cmp foreign.bin extracted.bin
echo "PASS: FAT$width independent bidirectional long-name and packed allocation exchange"
