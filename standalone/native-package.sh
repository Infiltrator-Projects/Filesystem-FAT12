#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Production compilation and Debian packaging only. QA is an independent CI step.
set -euo pipefail
umask 022
export LC_ALL=C
root=$(cd "$(dirname "$0")/.." && pwd -P)
repo='Filesystem-FAT12'
module='FAT12.so'
slug=$(printf '%s' "$repo" | tr '[:upper:]' '[:lower:]')
package="infiltrator-$slug"
version=$(cat "$root/VERSION")
[[ "$version" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]
if [[ "${1:-}" != compile ]]; then
    revision=$(git -C "$root" rev-parse HEAD)
    [[ "$revision" =~ ^[0-9a-f]{40}$ ]]
fi
[[ "$(dpkg --print-architecture)" == amd64 ]]
fail() { echo "$repo: $*" >&2; exit 1; }
as_root() { if [[ $(id -u) == 0 ]]; then "$@"; else sudo "$@"; fi; }
prepare_workspace() {
    [[ ! -L /Temporary ]] || fail '/Temporary must not be a symbolic link'
    local scratch=/Temporary
    # Compilation runs unprivileged, including inside isolated build workers.
    # Creating a system directory belongs to the installation path.
    if [[ ! -d "$scratch" || ! -w "$scratch" ]]; then
        if [[ ${1:-} == compile ]]; then
            scratch=${TMPDIR:-/tmp}
        elif [[ ! -d "$scratch" ]]; then
            as_root install -d -m 1777 "$scratch"
        fi
    fi
    [[ "$scratch" == /* && -d "$scratch" && -w "$scratch" ]] || fail 'No writable build directory'
    work=$(mktemp -d -- "$scratch/$slug.XXXXXXXX")
    export TMPDIR="$work" TMP="$work" TEMP="$work"
    trap 'rm -rf -- "$work"' EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
}
dependencies() {
    local missing=() p
    for p in build-essential binutils dpkg-dev cmake git util-linux; do
        if [[ "$(dpkg-query -W -f='${Status}' "$p" 2>/dev/null || true)" != 'install ok installed' ]]; then
            missing+=("$p")
        fi
    done
    if (( ${#missing[@]} )); then
        as_root apt-get -o DPkg::Lock::Timeout=-1 update
        as_root apt-get -o DPkg::Lock::Timeout=-1 install -y --no-install-recommends "${missing[@]}"
    fi
}
digest() { sha256sum "$1" | awk '{print $1}'; }
inspect() {
    local so=$1
    [[ -f "$so" && ! -L "$so" && "$(basename "$so")" == "$module" ]]
    readelf -h "$so" > "$work/elf-header"
    grep -Fq 'DYN (Shared object file)' "$work/elf-header"
    grep -Fq 'Advanced Micro Devices X86-64' "$work/elf-header"
    [[ "$(nm -D --defined-only --format=posix "$so" | awk '{sub(/@.*/, "", $1); print $1}' | sort -u)" == infiltrator_filesystem_api_v2 ]]
    readelf -dW "$so" > "$work/elf-dynamic"
    if grep -Fq '(NEEDED)' "$work/elf-dynamic"; then fail 'Unexpected FAT12 runtime dependency'; fi
    readelf -p .ifsmeta "$so" > "$work/elf-meta"
    grep -Fq 'IFS-MODULE:fat12:common2' "$work/elf-meta"
    readelf -Wr "$so" > "$work/elf-relocations"
    if grep 'R_X86_64_' "$work/elf-relocations" | grep -v 'R_X86_64_RELATIVE'; then fail 'Unsupported FAT12 relocation'; fi
    [[ -z "$(nm -D --undefined-only "$so")" ]]
}
compile_module() {
    local profile=$1 so=$2
    bash "$root/standalone/prepare-common.sh"
    local base="$root/native/filesystems/fat12"
    flags=(
        -std=c11 -fPIC -mno-red-zone -fno-stack-protector -fno-builtin
        -fno-tree-loop-distribute-patterns -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0
        -ffreestanding -fvisibility=hidden -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64
        -DIFS_FATFS_ONLY=12 -DIFS_CLASSIC_FAT_BITS=12
    )
    if [[ "$profile" == aggressive ]]; then
        flags+=(-O3 -march=native -mtune=native -flto=auto -mno-avx -mno-avx2 -mno-avx512f -mno-amx-tile)
    else
        flags+=(-O2 -march=x86-64 -mtune=generic)
    fi
    "${CC:-cc}" "${flags[@]}" -I "$base/module" -I "$base/portable" -I "$root/native/include" \
        -I "$root/src/infiltratr-common/include" -mgeneral-regs-only -fcf-protection=none -nostdlib -shared -Wl,-z,nopack-relative-relocs,-z,noexecstack,-z,max-page-size=4096 -Wl,-Bsymbolic \
        -Wl,-z,defs -Wl,-z,relro -Wl,-z,now -o "$so" "$base/module/fat12_classic_module.c" \
        "$base/portable/"{fat12_portable_module.c,fat12_engine.c,fat12_unicode.c,fat12_fatfs_libc.c} \
        "-Wl,--version-script=$root/standalone/v2-only.map"
}
build_package() {
    local profile=$1 output=$2 stage="$work/stage" so doc ver lto depends
    mkdir -p "$stage/System/Filesystems" "$stage/System/Resources/Documentation" "$stage/DEBIAN"
    so="$stage/System/Filesystems/$module"
    doc="$stage/System/Resources/Documentation/$repo.pdf"
    ver=$version
    lto=disabled
    if [[ "$profile" == aggressive ]]; then
        ver="$version+native1"; lto=enabled
    fi
    compile_module "$profile" "$so"
    bash "$root/tests/check-single-driver.sh" "$so"
    inspect "$so"
    install -m 0644 "$root/docs/FAT12.pdf" "$doc"
    [[ "$(head -c 5 "$doc")" == '%PDF-' ]]
    chmod 0755 "$so"
    {
        printf 'Package: %s\nVersion: %s\nArchitecture: amd64\n' "$package" "$ver"
        printf 'Section: admin\nPriority: optional\n'
        printf 'Maintainer: Infiltrator Projects <noreply@infiltrator-projects.invalid>\n'
        
        printf 'X-Infiltrator-Source-Revision: %s\nX-Infiltrator-Native-Profile: %s\n' "$revision" "$profile"
        printf 'X-Infiltrator-LTO: %s\nX-Infiltrator-PGO: disabled\n' "$lto"
        printf 'X-Infiltrator-Cflags: %s\n' "${flags[*]}"
        printf 'X-Infiltrator-Resource-SHA256: %s\nX-Infiltrator-PDF-SHA256: %s\n' "$(digest "$so")" "$(digest "$doc")"
        printf 'Description: Independent %s filesystem shared object for InfiltratorOS\n Installs the filesystem module and its PDF.\n' "$module"
    } > "$stage/DEBIAN/control"
    (cd "$stage" && md5sum "System/Filesystems/$module" "System/Resources/Documentation/$repo.pdf" > DEBIAN/md5sums)
    mkdir -p "$(dirname "$output")"
    dpkg-deb --root-owner-group --build "$stage" "$output"
    mkdir "$work/verify"
    dpkg-deb -x "$output" "$work/verify"
    [[ "$(find "$work/verify" ! -type d | wc -l)" == 2 ]]
    cmp "$so" "$work/verify/System/Filesystems/$module"
    cmp "$doc" "$work/verify/System/Resources/Documentation/$repo.pdf"
    [[ "$(dpkg-deb -f "$output" Package)" == "$package" && "$(dpkg-deb -f "$output" Version)" == "$ver" ]]
}
verify_install() {
    local ver=$1 profile=$2 so="/System/Filesystems/$module" doc="/System/Resources/Documentation/$repo.pdf"
    inspect "$so"
    [[ "$(dpkg-query -W -f='${Status}' "$package")" == 'install ok installed' ]]
    [[ "$(dpkg-query -W -f='${Version}' "$package")" == "$ver" ]]
    [[ "$(dpkg-query -W -f='${X-Infiltrator-Native-Profile}' "$package")" == "$profile" ]]
    [[ "$(dpkg-query -W -f='${X-Infiltrator-Source-Revision}' "$package")" == "$revision" ]]
    [[ "$(dpkg-query -W -f='${X-Infiltrator-Resource-SHA256}' "$package")" == "$(digest "$so")" ]]
    [[ "$(dpkg-query -W -f='${X-Infiltrator-PDF-SHA256}' "$package")" == "$(digest "$doc")" ]]
    [[ "$(dpkg-query -S "$so")" == "$package: $so" && "$(dpkg-query -S "$doc")" == "$package: $doc" ]]
    printf 'Installed and verified %s (%s)\n' "$so" "$ver"
}
case "${1:-}" in
compile)
    [[ $# == 3 ]]
    profile=$2
    [[ "$profile" == portable || "$profile" == aggressive ]] || fail "Invalid build profile"
    so=$(realpath -m "$3")
    [[ "$(basename "$so")" == "$module" ]] || fail "Output must be named $module"
    prepare_workspace compile
    mkdir -p "$(dirname "$so")"
    compile_module "$profile" "$so"
    inspect "$so"
    ;;
release)
    [[ $# == 1 ]]
    prepare_workspace
    dependencies
    mkdir -p "$root/dist"
    [[ -z "$(ls -A "$root/dist")" ]] || fail 'Refusing to mix release artifacts'
    build_package portable "$root/dist/${package}_${version}_amd64.deb"
    runfile="$root/dist/$slug-$version-native-installer.run"
    sed -e "s/@REVISION@/$revision/g" -e "s/@REPOSITORY@/$repo/g" "$root/standalone/native-run.sh.in" > "$runfile"
    chmod 0755 "$runfile"
    sha256sum "$root/dist/"*
    ;;
install)
    shift
    profile=aggressive; build_only=0; output=''; system=0
    while (( $# )); do
        case "$1" in
            --profile) [[ $# -ge 2 ]]; profile=$2; shift ;;
            --build-only) build_only=1 ;;
            --output) [[ $# -ge 2 ]]; output=$2; shift ;;
            --system-package-mode) system=1 ;;
            *) fail "Unknown option $1" ;;
        esac
        shift
    done
    [[ "$profile" == portable || "$profile" == aggressive ]] || fail 'Invalid build profile'
    [[ "$build_only" == 1 && -n "$output" || "$build_only" == 0 && -z "$output" ]] || fail 'Use --build-only with --output DIRECTORY'
    [[ "$system" == 0 || $(id -u) == 0 ]] || fail 'System package mode requires root'
    ver=$version; [[ "$profile" != aggressive ]] || ver="$version+native1"
    if [[ "$build_only" == 0 ]]; then
        installed=$(dpkg-query -W -f='${Version}' "$package" 2>/dev/null || true)
        if [[ -n "$installed" ]] && dpkg --compare-versions "$installed" gt "$ver"; then fail "Refusing downgrade from $installed to $ver"; fi
    fi
    prepare_workspace
    dependencies
    if [[ "$build_only" == 1 ]]; then
        mkdir -p "$output"; output=$(realpath "$output")
    else
        output="$work"
    fi
    deb="$output/${package}_${ver}_amd64.deb"
    [[ ! -e "$deb" ]] || fail "Output already exists: $deb"
    build_package "$profile" "$deb"
    if [[ "$build_only" == 1 ]]; then printf '%s\n' "$deb"; exit 0; fi
    as_root dpkg --install "$deb"
    verify_install "$ver" "$profile"
    ;;
*) fail 'Usage: native-package.sh compile PROFILE OUTPUT | release | install [--profile portable|aggressive] [--build-only --output DIRECTORY]' ;;
esac
