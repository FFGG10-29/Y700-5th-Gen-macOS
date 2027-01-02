#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail

# Y700 Gen 5 (TB323FU) — Dual-Boot UEFI Graphical Picker + KernelSU Auto-Arm Installer
# Run from a PC/Mac while the tablet is booted in rooted Android (Slot A) via the long-edge USB-C port.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MOD_LOCAL="$SCRIPT_DIR/ksu_module/dualboot_bootmenu"
source "$SCRIPT_DIR/deploy_picker.sh"
check_picker_args "$@"

install_gui() {
  [[ -f "$MOD_LOCAL/module.prop" && -f "$MOD_LOCAL/service.sh" && -f "$MOD_LOCAL/baldur-arm-once.sh" ]] || { echo "ERROR: Missing KernelSU module files in $MOD_LOCAL" >&2; exit 1; }
  check_adb_root_slot_a
  # Fail before changing the ESP or installing an automatic slot trigger.
  adb shell "su -c '/data/adb/baldur-set-tries1 --check-b-slot --require-sync'"
  deploy_picker gui
  echo "ALL_DEPLOYED_AND_ARMED"
}

uninstall_gui() {
  check_adb_root_slot_a
  deploy_picker gui
  echo "Uninstalled dualboot_bootmenu. BootControl confirmed Slot A."
}

case "$ACTION" in
  install)   install_gui ;;
  uninstall) uninstall_gui ;;
esac
