#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run both Android entry points against host fixtures, never a block device.
set -eu
cd "$(dirname "$0")"
out=$(mktemp -d)
trap 'cd / && rm -rf "$out"' EXIT
"${CC:-cc}" -O2 -Wall -Wextra -Werror b_slot_guard_host.c -o "$out/check"
module=../baldur-boot-gui/ksu_module/dualboot_bootmenu
for script in service.sh baldur-arm-once.sh; do
  sed -e 's|/data/adb/modules/dualboot_bootmenu/|./|g' \
      -e 's|/data/adb/|./|g' -e 's|/data/local/tmp/|./|g' \
      -e 's|/dev/block/by-name/macos_esp|./esp|g' \
      -e 's/bootctl/mock-bootctl/g' \
      -e 's/^  esp_bytes=1073741824$/  esp_bytes=4/' "$module/$script" > "$out/$script"
done
cd "$out"
cat > baldur-set-tries1 <<'EOF'
#!/bin/sh
case "$1" in
  --check-b-slot)
    if [ "$FAULT" = old-tool ] && [ "$#" -gt 1 ]; then exit 1; fi
    if [ "$FAULT" = blank ]; then FIXTURE=xbl_b; fi
    if [ "$FAULT" = recheck ] && [ -e esp ]; then exit 2; fi
    if [ "$FAULT" = bad-lun ]; then echo /dev/block/sdf7; exit 0; fi
    exec ./check "$@" ;;
  /dev/block/sdf) ;;
  *) exit 1 ;;
esac
echo "tries $*" >> calls
if [ "$2" = --dry ]; then
  [ "$FAULT" = dry-marker ] || echo "DRY RUN OK"
  [ "$FAULT" != dry ]
else
  [ "$FAULT" = write-marker ] || echo "SET_TRIES1_OK!"
  [ "$FAULT" != write ]
fi
EOF
cat > mock <<'EOF'
#!/bin/sh
case "${0##*/}" in
  getprop) if [ "$FAULT" = slot ]; then echo _b; else echo _a; fi ;;
  service)
    if [ "$1" = check ]; then echo "IBootControl: found"; exit 0; fi
    [ -d baldur-arm-once.lock ] || exit 1
    if [ "$3" = 1 ]; then
      [ "$VERIFY" != unsupported ] || exit 1
      case "$FAULT" in
        exception) echo "Result: Parcel(ffffffff 00000000   '........')" ;;
        malformed) echo "Result: Parcel(00000000 00000000 00000001)" ;;
        *) printf "Result: Parcel(\t00000000 0000000%s   '........')\n" "$(cat next)" ;;
      esac
      exit 0
    fi
    echo "$*" >> calls
    [ "$5" != 1 ] || [ "$FAULT" != hal ] || exit 1
    [ "$5" != 0 ] || [ "$VERIFY" != reject ] || exit 1
    [ "$FAULT:$5" != ignore-b:1 ] && [ "$FAULT:$5" != ignore-a:0 ] || exit 0
    echo "$5" > next ;;
  blockdev)
    if [ "$1" = --getsize64 ]; then
      if [ "$FAULT" = concurrent ]; then
        # Run real contenders while the first update owns the image and lock.
        for mode in --update-esp-stdin --menu; do
          if FAULT=none bash ./baldur-arm-once.sh "$mode" < rival.gz > contender 2>&1 ||
             ! grep -q 'Cannot acquire' contender || [ ! -d baldur-arm-once.lock ]; then
            exit 1
          fi
          echo "blocked $mode" >> calls
        done
      fi
      if [ "$FAULT" = capacity ]; then echo 3; else echo 8; fi
      exit 0
    fi
    echo "$*" >> calls
    if [ -e flushed ]; then [ "$FAULT" != final-flush ] || exit 1
    else touch flushed; [ "$FAULT" != flush ] || exit 1; fi ;;
  sync)
    echo sync >> calls
    if [ "$FAULT" = esp-sync ] && [ -e esp ] && [ ! -e flushed ]; then exit 1; fi
    if [ "$FAULT" = sync ] && [ -e flushed ] && ! grep -q 'i32 0' calls; then exit 1; fi
    if [ "$VERIFY" = sync ] && grep -q 'i32 0' calls; then exit 1; fi ;;
  mock-bootctl)
    [ "$1" = get-active-boot-slot ] || exit 1
    if [ "$FAULT" = dry ] && ! grep -q 'i32 0' calls; then cat next; exit 0; fi
    case "$VERIFY" in
      unsupported) echo 0; exit 1 ;;
      hidl-bootctl) echo "Error getting bootctrl v1.0 module." >&2; exit 1 ;;
      unknown) echo unknown ;;
      stuck) echo 1 ;;
      *) cat next ;;
    esac ;;
  dd)
    [ "$1" = of=./esp ] || exit 1
    echo "dd next=$(cat next)" >> calls
    [ -e baldur-esp-incomplete ] && [ "$(cat next)" = 0 ] || exit 1
    case "$FAULT" in
      dd) head -c 2 > esp; exit 1 ;;
      corrupt) cat > esp; printf oops > esp ;;
      *) cat > esp ;;
    esac ;;
  reboot) echo reboot >> calls; exit 1 ;;
esac
EOF
chmod +x baldur-set-tries1 mock
for cmd in getprop service blockdev sync mock-bootctl dd reboot; do cp mock "$cmd"; done
export PATH="$PWD:$PATH" FIXTURE FAULT=none VERIFY=ok
echo 0 > next
for device in /dev/block/sdf /dev/block/sdg; do
  status=0
  MSYS2_ARG_CONV_EXCL=/dev/block/ FIXTURE=xbl_b ./check "$device" 2>error || status=$?
  [ "$status" = 2 ]
  case "$device" in
    /dev/block/sdf) grep -q 'xbl_b.*blank' error ;;
    /dev/block/sdg) grep -q 'expected boot LUN' error ;;
  esac
done
echo "PASS: direct write refused for blank firmware or wrong LUN"
for FIXTURE in missing tiny read-error short erased split alias xbl_b xbl_config_b uefi_b abl_b tz_b init_boot_b; do
  if sh ./service.sh || [ -e calls ] || ! grep -q 'Cannot arm Slot B' dualboot_bootmenu.log; then
    echo "FAIL: $FIXTURE should stop before any slot change" >&2
    exit 1
  fi
  echo "PASS: $FIXTURE refused before IBootControl"
done
FIXTURE=populated
sh ./service.sh
grep -q '^ARMED_OK:' dualboot_bootmenu.log
diff -u - calls <<'EOF'
call android.hardware.boot.IBootControl/default 9 i32 1
--flushbufs /dev/block/sdf
tries /dev/block/sdf --dry
tries /dev/block/sdf
sync
--flushbufs /dev/block/sdf
EOF
echo "PASS: populated B, resolved boot LUN and dry-run before write"

# Android sh supports pipefail. Use bash for the ESP pipeline on dash hosts.
manual() {
  rm -f esp flushed
  : > calls
  if [ "${1:-0}" != keep ]; then echo "${1:-0}" > next; fi
  image=upload.gz
  printf test | gzip > "$image"
  case "$FAULT" in
    gzip) echo corrupt > "$image" ;;
    empty) gzip < /dev/null > "$image" ;;
    truncated) printf bad | gzip > "$image" ;;
    oversized) printf extra | gzip > "$image" ;;
  esac
  if [ "$FAULT" = interrupt ]; then
    # Interrupt only the isolated test shell, immediately after the B request.
    bash -c '
      blockdev() {
        if [ "$1" = --flushbufs ]; then kill -TERM "$$"; fi
        command blockdev "$@"
      }
      . ./baldur-arm-once.sh --update-esp-stdin
    ' < "$image" > log 2>&1
  elif [ "$FAULT" = replace ]; then
    # After the first gzip pass, replace the public upload and the old
    # fixed path with a shorter, valid stream before the writer starts.
    bash -c '
      wc() {
        command wc "$@" || return 1
        printf x | gzip > upload.gz
        cp upload.gz baldur-macos-esp.img.gz
      }
      . ./baldur-arm-once.sh --update-esp-stdin
    ' < "$image" > log 2>&1
  else
    bash ./baldur-arm-once.sh --update-esp-stdin < "$image" > log 2>&1
  fi
}
for FAULT in slot blank old-tool bad-lun capacity gzip empty truncated oversized dd corrupt esp-sync recheck; do
  if manual || grep -Eq 'i32|reboot' calls || grep -Eq 'ARMED_OK|ROLLBACK_' log; then
    echo "FAIL: $FAULT should stop before any slot change" >&2
    exit 1
  fi
  case "$FAULT" in
    slot|blank|old-tool|bad-lun|capacity|gzip|empty|truncated|oversized) [ ! -e esp ] ;;
    recheck) [ "$(cat esp)" = test ] ;;
  esac
  echo "PASS: $FAULT stopped before switching"
done
for FAULT in hal ignore-b interrupt flush dry dry-marker write write-marker sync final-flush; do
  if manual || grep -q ARMED_OK log; then
    echo "FAIL: $FAULT reported success" >&2
    exit 1
  fi
  grep -q '^ROLLBACK_CONFIRMED:' log
  grep -E 'i32|reboot' calls > slots
  diff -u - slots <<'EOF'
call android.hardware.boot.IBootControl/default 9 i32 1
call android.hardware.boot.IBootControl/default 9 i32 0
EOF
  echo "PASS: $FAULT requested Slot A"
done
FAULT=dry
for VERIFY in reject sync stuck unsupported unknown; do
  rm -f flushed
  : > calls
  if sh ./service.sh || grep -Eq 'ARMED_OK|ROLLBACK_CONFIRMED' dualboot_bootmenu.log; then
    echo "FAIL: $VERIFY misreported rollback" >&2
    exit 1
  fi
  grep -q 'i32 0' calls
  case "$VERIFY" in
    unsupported|unknown) grep -q '^ROLLBACK_UNVERIFIED:' dualboot_bootmenu.log ;;
    *) grep -q '^ROLLBACK_FAILED:' dualboot_bootmenu.log ;;
  esac
  echo "PASS: $VERIFY rollback not reported as confirmed"
done
FAULT=none VERIFY=ok
manual
grep -q '^ARMED_OK:' log
[ "$(cat esp)" = test ]
if grep -Eq 'i32 0|reboot' calls; then exit 1; fi
echo "PASS: manual ESP update armed without rebooting"

FAULT=replace
manual
grep -q '^ARMED_OK:' log
[ "$(gzip -dc baldur-macos-esp.img.gz)" = x ]
[ "$(cat esp)" = test ]
echo "PASS: replacing the uploaded gzip after validation cannot change the ESP write"

FAULT=concurrent
printf next | gzip > rival.gz
manual
grep -q '^blocked --update-esp-stdin$' calls
grep -q '^blocked --menu$' calls
[ "$(grep -c 'i32' calls)" = 1 ]
[ "$(cat esp)" = test ]
grep -q '^ARMED_OK:' log
[ ! -e baldur-arm-once.lock ]
echo "PASS: concurrent ESP and menu requests blocked without disturbing the owner"

# Carry the actual result of a successful KernelSU run into the manual update.
FAULT=none
echo 0 > next
sh ./service.sh
[ "$(cat next)" = 1 ]
for FAULT in dd corrupt esp-sync recheck; do
  if [ "$FAULT" != dd ]; then echo 1 > next; fi
  if manual keep || grep -q ARMED_OK log; then exit 1; fi
  [ "$(cat next)" = 0 ]
  grep -E 'i32|^dd ' calls > events
  diff -u - events <<'EOF'
call android.hardware.boot.IBootControl/default 9 i32 0
dd next=0
EOF
  if [ "$FAULT" = dd ]; then [ "$(cat esp)" = te ]; fi
  if [ "$FAULT" != recheck ]; then
    if sh ./service.sh || ! grep -q 'Incomplete ESP' dualboot_bootmenu.log; then exit 1; fi
    [ "$(cat next)" = 0 ]
  fi
  echo "PASS: pre-armed B restored to A before $FAULT"
done
for scenario in reject ignore-a stuck unknown unsupported sync; do
  FAULT=none VERIFY=$scenario
  if [ "$scenario" = ignore-a ]; then FAULT=ignore-a VERIFY=ok; fi
  if manual 1 || [ -e esp ] || grep -Eq '^dd |i32 1|reboot' calls; then exit 1; fi
  grep -q 'Refusing to write' log
  if [ "$scenario" = unsupported ] || [ "$scenario" = unknown ]; then
    if grep -q i32 calls || sh ./service.sh || grep -q i32 calls; then exit 1; fi
  fi
  echo "PASS: $scenario prevented any ESP write"
done
VERIFY=ok FAULT=none
manual 1
[ "$(cat next)" = 1 ] && grep -q '^ARMED_OK:' log
[ ! -e baldur-esp-incomplete ]
echo "PASS: verified ESP update can arm B again"

# Stock ZUXOS exposes the AIDL HAL without a bootctl binary.
mv mock-bootctl bootctl.off
for FAULT in exception malformed; do
  if manual 1 || [ -e esp ] || grep -Eq 'i32|^dd ' calls; then exit 1; fi
  echo "PASS: AIDL $FAULT refused before writing"
done
FAULT=none
manual 1
grep -q '^dd next=0' calls
grep -q '^ARMED_OK:' log
echo "PASS: strict AIDL next-slot query without bootctl"

# KernelSU puts a legacy HIDL v1.0 bootctl in PATH that fails on Android 16
# AIDL-only ZUXOS; next_slot must fall back to strict AIDL IBootControl.
mv bootctl.off mock-bootctl
VERIFY=hidl-bootctl FAULT=none
manual 1
grep -q '^dd next=0' calls
grep -q '^ARMED_OK:' log
echo "PASS: legacy HIDL bootctl failure falls back to strict AIDL"
