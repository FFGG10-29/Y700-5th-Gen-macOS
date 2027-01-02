#!/system/bin/sh
# Shared by the manual ESP update and the KernelSU boot menu. Never reboot here.
hal=android.hardware.boot.IBootControl/default
incomplete=/data/adb/baldur-esp-incomplete

# ro.boot.slot_suffix only describes the running OS. Prefer bootctl when it
# succeeds; KernelSU bundles a legacy HIDL v1.0 /data/adb/ksu/bin/bootctl in
# PATH that fails on Android 16 AIDL-only ROMs ("Error getting bootctrl v1.0
# module."), so fall back to IBootControl AIDL v1 transaction 1
# (getActiveBootSlot, NOT 2 getCurrentSlot). Accept only an OK binder status
# and one 0/1 int32.
next_slot() {
  if command -v bootctl >/dev/null 2>&1; then
    if active=$(bootctl get-active-boot-slot 2>/dev/null); then
      case "$active" in 0|1) echo "$active"; return 0 ;; *) return 1 ;; esac
    fi
  fi
  reply=$(service call "$hal" 1) || return 1
  case "$(printf '%s' "$reply" | tr -d '[:space:]')" in
    "Result:Parcel(0000000000000000'........')") echo 0 ;;
    "Result:Parcel(0000000000000001'........')") echo 1 ;;
    *) return 1 ;;
  esac
}

# Called under the update lock, immediately before a destructive operation.
ensure_next_a() {
  if ! slot=$(getprop ro.boot.slot_suffix) || [ "$slot" != _a ] ||
     ! active=$(next_slot); then
    echo "ERROR: Cannot verify running and next boot slots. Refusing to write." >&2
    return 1
  fi
  if [ "$active" = 1 ]; then
    echo "Slot B was armed. Restoring Slot A before modifying the ESP."
    if ! service call "$hal" 9 i32 0 || ! sync || [ "$(next_slot)" != 0 ]; then
      echo "ERROR: Could not confirm Slot A. Refusing to write. Do not reboot." >&2
      return 1
    fi
  fi
}

preflight() {
  if ! slot=$(getprop ro.boot.slot_suffix) || [ "$slot" != _a ]; then
    echo "ERROR: Expected Android Slot A. Cannot arm Slot B." >&2
    return 1
  fi
  if ! lun=$("$tool" --check-b-slot --require-sync); then
    echo "ERROR: Check Slot B firmware and update baldur-set-tries1. Cannot arm Slot B." >&2
    return 1
  fi
  case "$lun" in
    /dev/block/sd[a-z]) ;;
    *) echo "ERROR: Unexpected boot LUN: $lun. Cannot arm Slot B." >&2; return 1 ;;
  esac
}

run_tries() {
  expected=$1
  shift
  result=$("$tool" "$lun" "$@")
  status=$?
  printf '%s\n' "$result"
  if [ "$status" != 0 ] || ! printf '%s\n' "$result" | grep "^$expected" >/dev/null; then
    echo "ERROR: baldur-set-tries1 failed or missing '$expected' (exit $status)." >&2
    return 1
  fi
}

rollback() {
  echo "ERROR: Failed to arm Slot B. Do not reboot. Requesting Slot A." >&2
  failed=0
  service call "$hal" 9 i32 0 || failed=1
  sync || failed=1
  # A successful service command alone does not prove the HAL changed slots.
  # ro.boot.slot_suffix describes this boot, not the next one.
  active=$(next_slot) || active=unknown
  if [ "$failed" = 1 ] || [ "$active" = 1 ]; then
    echo "ROLLBACK_FAILED: Check BootControl and verify the next slot before reboot." >&2
  elif [ "$active" = 0 ]; then
    echo "ROLLBACK_CONFIRMED: BootControl reports Slot A for the next boot." >&2
  else
    echo "ROLLBACK_UNVERIFIED: Cannot confirm the next boot slot. Do not reboot." >&2
  fi
}

# Caller owns the update lock and keeps rollback armed until its commit.
arm_slot_b() {
  preflight || return 1
  echo "Boot LUN: $lun"
  needs_rollback=1
  service call "$hal" 9 i32 1 &&
    blockdev --flushbufs "$lun" &&
    run_tries "DRY RUN OK" --dry &&
    run_tries "SET_TRIES1_OK!" &&
    sync && blockdev --flushbufs "$lun" && [ "$(next_slot)" = 1 ]
}

if [ "$1" = --slot-functions ]; then return 0; fi

case "$1" in
  --next-slot) next_slot; exit $? ;;
  --update-esp-stdin) tool=/data/local/tmp/baldur-set-tries1 ;;
  --menu) tool=/data/adb/baldur-set-tries1 ;;
  *) echo "Usage: $0 --next-slot | --update-esp-stdin < image.gz | --menu" >&2; exit 1 ;;
esac

# Both entry points own the same lock through the last flush or rollback.
# Only its creator may remove it. Never reclaim another process's directory.
lock=/data/adb/baldur-arm-once.lock
image=$lock/esp.img.gz
needs_rollback=0
finish() {
  trap '' HUP INT TERM PIPE
  trap - EXIT
  if [ "$needs_rollback" = 1 ]; then
    rollback
  fi
  if ! rm -f "$image" || ! rmdir "$lock"; then
    echo "ERROR: Could not release $lock. Check the update before retrying." >&2
    exit 1
  fi
}

umask 077
if ! mkdir "$lock"; then
  echo "ERROR: Cannot acquire $lock. Check for an update in progress. Slots unchanged." >&2
  exit 1
fi
trap 'finish' EXIT
trap 'exit 1' HUP INT TERM PIPE

if [ "$1" = --update-esp-stdin ]; then
  set -o pipefail || exit 1
  preflight || exit 1
  # Independent offsets for length, write and readback verification.
  if [ -t 0 ] || ! cat > "$image"; then
    echo "ERROR: Expected a gzip image on stdin. Slots unchanged." >&2
    exit 1
  fi
  exec 3<"$image" 4<"$image" 5<"$image" || exit 1
  rm -f "$image" || exit 1
  esp=/dev/block/by-name/macos_esp
  # Check the complete gzip stream before opening the ESP for writing.
  # pack-baldur-esp.py produces a 1 GiB image, even for larger partitions.
  esp_bytes=1073741824
  if ! capacity=$(blockdev --getsize64 "$esp") || ! [ "$capacity" -ge "$esp_bytes" ] ||
     ! bytes=$(gzip -dc <&3 | wc -c) || ! [ "$bytes" -eq "$esp_bytes" ]; then
    echo "ERROR: Expected a complete 1 GiB ESP image and sufficient space. Slots unchanged." >&2
    exit 1
  fi
  ensure_next_a || exit 1
  # A later KernelSU invocation must not arm a partially overwritten ESP.
  if ! touch "$incomplete" || ! sync ||
     ! gzip -dc <&4 | dd of="$esp" bs=4M conv=fsync || ! sync ||
     ! gzip -dc <&5 | cmp -n "$esp_bytes" "$esp" ||
     ! rm -f "$incomplete" || ! sync; then
    echo "ERROR: ESP update or readback failed. Do not reboot. Repeat the full ESP update." >&2
    exit 1
  fi
  exec 3<&- 4<&- 5<&-
elif [ -e /data/adb/dualboot_bootmenu_disable ]; then
  echo "ERROR: Menu disabled. Cannot arm Slot B." >&2
  exit 1
elif [ -e "$incomplete" ]; then
  echo "ERROR: Incomplete ESP update. Repeat the full ESP update before arming." >&2
  exit 1
elif ! next_slot >/dev/null; then
  echo "ERROR: Cannot verify next boot slot. Cannot arm Slot B." >&2
  exit 1
fi

# Recheck the boot LUN and firmware after any ESP write.
if arm_slot_b; then
  needs_rollback=0
  finish
  if [ "$1" = --menu ]; then
    echo "ARMED_OK: Next reboot/power-on will launch BaldurBootGui.efi (Android / macOS)."
  else
    echo "ARMED_OK: Slot B armed for one boot."
  fi
  exit 0
fi
exit 1
