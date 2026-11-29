#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Embed the independently built baseline AMD64 firmware image in the
# existing hosted shared object. Never execute the ELF during this step.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
module=$(realpath "${1:?hosted module required}")
[[ $(basename "$module") == FAT12.so && -f "$module" && ! -L "$module" ]]
bash "$root/standalone/prepare-common.sh"
common="$root/src/infiltratr-common/include"
# The one dependency pin is authoritative for every header and profile.
# Compare against that exact Git object, not a stale duplicated hash.
pin=$(cat "$root/standalone/COMMON_REVISION")
expected=$(git -C "$root/src/infiltratr-common" rev-parse "$pin:include/infiltratr/filesystem_module_v2.h")
test "$(git hash-object "$common/infiltratr/filesystem_module_v2.h")" = "$expected"
work=$(mktemp -d "$(dirname "$module")/.firmware-XXXXXX")
trap 'rm -rf -- "$work"' EXIT
cmake -S "$root/module/firmware" -B "$work/build" -DCOMMON_INCLUDE_DIR="$common"
cmake --build "$work/build"
firmware="$work/build/FAT12.so"
test -s "$firmware"
test "$(nm -D --defined-only "$firmware" | awk '{print $3}')" = infiltrator_filesystem_api_v2
test -z "$(nm -D --undefined-only "$firmware")"
! readelf -dW "$firmware" | grep -E 'NEEDED|SONAME|INIT_ARRAY|FINI_ARRAY|RELR'
objdump -d "$firmware" > "$work/disassembly"
! grep -E '(%[xyz]mm[0-9]+|%st\(|%mm[0-9]+|%k[0-7]([,[:space:]]|$))' "$work/disassembly"
objcopy --add-section ".infiltrator_boot=$firmware" --set-section-flags .infiltrator_boot=readonly "$module" "$work/carrier.so"
objcopy --dump-section ".infiltrator_boot=$work/extracted.so" "$work/carrier.so" "$work/verify-carrier.so"
cmp "$firmware" "$work/extracted.so"
mv -f "$work/carrier.so" "$module"
