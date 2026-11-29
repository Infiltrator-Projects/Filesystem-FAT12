#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
root=$(git rev-parse --show-toplevel)
revision=$(cat "$root/standalone/COMMON_REVISION")
actual=$(git -C "$root" ls-tree HEAD src/infiltratr-common | awk '{print $3}')
[[ "$revision" == "$actual" ]]
temp=$(mktemp -d)
trap 'rm -rf "$temp"' EXIT
git -C "$root" archive HEAD | tar -xf - -C "$temp"
make -C "$temp" check
[[ "$(git -C "$temp/src/infiltratr-common" rev-parse HEAD)" == "$revision" ]]
