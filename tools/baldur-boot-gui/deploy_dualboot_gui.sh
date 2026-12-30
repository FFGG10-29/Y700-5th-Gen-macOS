#!/usr/bin/env bash
set -euo pipefail

# Y700 Gen 5 (TB323FU) — Dual-Boot UEFI Graphical Picker + KernelSU Auto-Arm Installer
# Run from a PC/Mac while the tablet is booted in rooted Android (Slot A) via the long-edge USB-C port.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MOD_LOCAL="$SCRIPT_DIR/ksu_module/dualboot_bootmenu"
source "$SCRIPT_DIR/deploy_picker.sh"
check_picker_args "$@"

install_gui() {
  [[ -f "$MOD_LOCAL/module.prop" && -f "$MOD_LOCAL/service.sh" ]] || { echo "ERROR: Missing KernelSU module files in $MOD_LOCAL" >&2; exit 1; }
  check_adb_root_slot_a
  deploy_picker gui
  adb push "$MOD_LOCAL/module.prop" /data/local/tmp/dualboot_module.prop >/dev/null
  adb push "$MOD_LOCAL/service.sh" /data/local/tmp/dualboot_service.sh >/dev/null
  echo "Installing KernelSU module dualboot_bootmenu & arming Slot B (tries=1)..."
  adb shell "su -c '
    set -e
    mkdir -p /data/adb/modules/dualboot_bootmenu
    mv /data/local/tmp/dualboot_module.prop /data/adb/modules/dualboot_bootmenu/module.prop
    mv /data/local/tmp/dualboot_service.sh /data/adb/modules/dualboot_bootmenu/service.sh
    chmod 644 /data/adb/modules/dualboot_bootmenu/module.prop
    chmod 755 /data/adb/modules/dualboot_bootmenu/service.sh
    rm -f /data/adb/dualboot_bootmenu_disable

    if [ ! -x /data/adb/baldur-set-tries1 ]; then
      echo \"WARNING: /data/adb/baldur-set-tries1 not found; module installed but Slot B not armed.\"
      exit 0
    fi
    if ! sh /data/adb/modules/dualboot_bootmenu/service.sh; then
      cat /data/adb/dualboot_bootmenu.log
      exit 1
    fi
    cat /data/adb/dualboot_bootmenu.log
    grep -q \"^ARMED_OK:\" /data/adb/dualboot_bootmenu.log
    echo \"ALL_DEPLOYED_AND_ARMED\"
  '"
}

uninstall_gui() {
  check_adb_root_slot_a
  deploy_picker gui
  echo "Uninstalling dualboot_bootmenu module and reverting to Slot A..."
  adb shell "su -c '
    set -e
    rm -rf /data/adb/modules/dualboot_bootmenu /data/adb/dualboot_bootmenu.log /data/adb/dualboot_bootmenu_disable
    service call android.hardware.boot.IBootControl/default 9 i32 0
  '"
  echo "Uninstalled cleanly. Next reboot goes directly into Android (Slot A)."
}

case "$ACTION" in
  install)   install_gui ;;
  uninstall) uninstall_gui ;;
esac
