#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
export LC_ALL=C
root=$(cd "$(dirname "$0")/.." && pwd)
provider=$(realpath "$1")
width="$2"
boot=$(realpath "$3")
ovmf=$(realpath "$4")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
python3 - "$provider" "$work/expected_digest.h" <<'PY'
import hashlib,sys
from pathlib import Path
d=hashlib.sha256(Path(sys.argv[1]).read_bytes()).digest()
Path(sys.argv[2]).write_text("static const unsigned char expected_digest[32]={"+",".join(hex(x) for x in d)+"};\n")
PY
flags=(-std=gnu11 -O2 -Wall -Wextra -Werror -fpic -fshort-wchar -mno-red-zone -fno-stack-protector
 -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns -mgeneral-regs-only
 -DEFIX64 -DEFI_FUNCTION_WRAPPER -D__MAKEWITH_GNUEFI "-DFAT_WIDTH=$width"
 -I/usr/include/efi -I/usr/include/efi/x86_64 -I/usr/include/efi/protocol
 -I"$root/src/infiltratr-common/include" -I"$boot/boot" -I"$work")
gcc "${flags[@]}" -c "$root/tests/firmware.c" -o "$work/test.o"
objects=("$work/test.o")
for s in common_v2_elf common_v2_module common_v2_memory common_v2_uefi_memory common_v2_trust; do
 gcc "${flags[@]}" -c "$boot/boot/$s.c" -o "$work/$s.o"
 objects+=("$work/$s.o")
done
ld -nostdlib -znocombreloc -T /usr/lib/elf_x86_64_efi.lds -shared -Bsymbolic /usr/lib/crt0-efi-x86_64.o "${objects[@]}" -L/usr/lib -lefi -lgnuefi -o "$work/test.so"
test -z "$(nm -u "$work/test.so")"
objcopy -j .text -j .sdata -j .data -j .dynamic -j .dynsym -j .rodata -j .rel -j .rela -j .reloc --target=efi-app-x86_64 "$work/test.so" "$work/BOOTX64.EFI"
truncate -s 64M "$work/esp.img";mkfs.fat -F32 "$work/esp.img"
mmd -i "$work/esp.img" ::/EFI ::/EFI/BOOT
mcopy -i "$work/esp.img" "$work/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$work/esp.img" "$provider" ::/provider.so
truncate -s 68M "$work/boot.img"
sgdisk --clear --new=1:2048:+64M --typecode=1:ef00 "$work/boot.img"
dd if="$work/esp.img" of="$work/boot.img" bs=1M seek=1 conv=notrunc status=none
case "$width" in 12) size=1474560;;16) size=16777216;;*) exit 2;;esac
for id in A B; do
 truncate -s "$size" "$work/$id.img";mkfs.fat -F "$width" "$work/$id.img"
 printf '%s' "$id" > "$work/proof-$id"
 mcopy -i "$work/$id.img" "$work/proof-$id" ::/PROOF.TXT
 fsck.fat -n "$work/$id.img"
done
cp "$ovmf/OVMF_VARS_4M.fd" "$work/vars.fd"
test -s "$ovmf/OVMF_CODE_4M.fd"
status=0
timeout 120 qemu-system-x86_64 -machine q35,accel=tcg -cpu max -m 512 -display none -serial none -monitor none -net none -no-reboot \
 -fw_cfg name=opt/org.tianocore/UninstallMemAttrProtocol,string=no \
 -drive "if=pflash,format=raw,readonly=on,file=$ovmf/OVMF_CODE_4M.fd" -drive "if=pflash,format=raw,file=$work/vars.fd" \
 -drive "if=none,format=raw,id=boot,file=$work/boot.img" -device virtio-blk-pci,drive=boot,bootindex=1 \
 -drive "if=none,format=raw,id=a,file=$work/A.img" -device virtio-blk-pci,drive=a,bootindex=2 \
 -drive "if=none,format=raw,id=b,file=$work/B.img" -device virtio-blk-pci,drive=b,bootindex=3 \
 -debugcon "file:$work/debug.log" -global isa-debugcon.iobase=0xe9 -device isa-debug-exit,iobase=0xf4,iosize=0x04 || status=$?
cat "$work/debug.log"
test "$status" = 33
grep -Fx 'FAT-UEFI-COMMON-V2-PASS' "$work/debug.log"
for id in A B; do
 fsck.fat -n "$work/$id.img"
 mcopy -i "$work/$id.img" ::/RESULT.BIN "$work/restored-$id"
 python3 -c 'import sys; sys.stdout.buffer.write(bytes(ord(sys.argv[1])+i for i in range(4)))' "$id" > "$work/expected-$id"
 cmp "$work/restored-$id" "$work/expected-$id"
 mcopy -i "$work/$id.img" ::/PROOF.TXT "$work/proof-read-$id"
 cmp "$work/proof-$id" "$work/proof-read-$id"
done
echo 'REAL OVMF FAT COMMON V2 AND CANONICAL MEDIA VERIFICATION PASS'
