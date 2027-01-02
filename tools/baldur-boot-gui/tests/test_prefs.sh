#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run from any working directory with sh tools/baldur-boot-gui/tests/test_prefs.sh.
set -eu
cd "$(dirname "$0")"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

# Use the picker itself with just the three AArch64 hardware accessors
# replaced by the C host model. No firmware, device, or disk image is needed.
sed -E '/^static (inline )?[^ ]+ (mmio_rd32|mmio_wr32|is_va_mapped_el1)\(/,/^}/d' \
    ../src/baldur_boot_gui.c > "$out/picker.inc"
"${CC:-cc}" -std=c11 -O2 -D_FORTIFY_SOURCE=0 -fshort-wchar -fno-builtin -Wall -Wextra -Werror \
    -I"$out" -I../src prefs_host.c -o "$out/prefs"
"$out/prefs"
