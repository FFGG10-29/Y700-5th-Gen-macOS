#!/system/bin/sh
# Wait for IBootControl HAL instead of sleeping 8s after boot_completed, so even
# an immediate reboot from Android lockscreen reliably launches BaldurBootGui.efi.
LOG=/data/adb/dualboot_bootmenu.log
{
  echo "=== $(date) dualboot_bootmenu service.sh ==="
  if [ -f /data/adb/dualboot_bootmenu_disable ]; then
    echo "Disabled by /data/adb/dualboot_bootmenu_disable; skipping."
    exit 0
  fi

  SLOT=$(getprop ro.boot.slot_suffix)
  if [ "$SLOT" != "_a" ]; then
    echo "Current slot is '$SLOT' (not '_a'); refusing to touch slots."
    exit 0
  fi

  if [ ! -x /data/adb/baldur-set-tries1 ]; then
    echo "ERROR: /data/adb/baldur-set-tries1 missing!"
    exit 1
  fi

  # Wait up to 30s for IBootControl HAL to be registered (usually ready in 1-2s).
  TRIES=0
  while ! service check android.hardware.boot.IBootControl/default 2>/dev/null | grep -q ": found"; do
    TRIES=$((TRIES + 1))
    if [ "$TRIES" -ge 30 ]; then
      echo "ERROR: IBootControl HAL not ready after 30s"
      exit 1
    fi
    sleep 1
  done

  sh /data/adb/modules/dualboot_bootmenu/baldur-arm-once.sh --menu
} >"$LOG" 2>&1
