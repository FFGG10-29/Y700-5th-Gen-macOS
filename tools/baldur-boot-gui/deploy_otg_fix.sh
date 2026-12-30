#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Cold-boot SM8850 USB30 OTG fix installer (BaldurBootGui.efi).
# Upstream contribution: https://github.com/fxxx23333/y700-gen5-macos-bugfixes
set -euo pipefail

# Y700 Gen 5 (TB323FU) macOS 27.3 — USB OTG Cold-Start Fix Installer (BaldurBootGui.efi)
# Run from a PC/Mac while the tablet is booted in rooted Android (Slot A) via the long-edge USB-C port.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/deploy_picker.sh"
check_picker_args "$@"
check_adb_root_slot_a
deploy_picker otg_gui
echo "USB30 cold-start fix: $ACTION complete."
