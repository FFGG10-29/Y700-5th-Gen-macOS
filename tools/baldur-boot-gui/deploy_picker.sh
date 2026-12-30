#!/usr/bin/env bash
# Shared by deploy_dualboot_gui.sh and deploy_otg_fix.sh.

check_picker_args() {
  ACTION=${1:-install}
  REMEMBER=0
  if [[ $# -le 1 && ($ACTION == install || $ACTION == uninstall) ]]; then
    return
  fi
  if [[ $# == 2 && $ACTION == install && $2 == --remember ]]; then
    REMEMBER=1
    return
  fi
  echo "Usage: $0 {install [--remember]|uninstall}" >&2
  exit 1
}

check_adb_root_slot_a() {
  command -v adb >/dev/null 2>&1 || { echo "ERROR: adb not found in PATH." >&2; exit 1; }
  adb wait-for-device
  local slot
  slot="$(adb shell "getprop ro.boot.slot_suffix" | tr -d '\r\n')"
  if [[ "$slot" != "_a" ]]; then
    echo "ERROR: Expected Android Slot _a, got '$slot'. Aborting." >&2
    exit 1
  fi
  adb shell "su -c 'id'" | grep -q "uid=0" || { echo "ERROR: Root (su) access required." >&2; exit 1; }
}

# Each su process owns its own mount. Pass the script on stdin so only the
# Android shell expands variables and sets traps.
picker_esp() {
  adb shell -T "su -c 'sh -s -- $stage $mode $REMEMBER $*'" <<'ANDROID'
set -eu
stage=$1
mode=$2
remember=$3
action=$4

fail() { echo "ERROR: $*" >&2; exit 1; }

if [ "$remember" = 1 ]; then
  case "$(getprop ro.product.device):$(getprop ro.product.model)" in
    TB323FU:*|TB-323FU:*|*:TB323FU|*:TB-323FU|*:"Lenovo TB323FU"|*:"Lenovo TB-323FU") ;;
    *) fail "Expected TB323FU for --remember" ;;
  esac
  nvmem=
  for dev in /sys/bus/nvmem/devices/*; do
    node=$dev/of_node
    if [ ! -e "$node" ]; then node=$dev/device/of_node; fi
    case "$(readlink -f "$node" 2>/dev/null)" in
      */pmic@0/*@7100|*/pmic@0,0/*@7100) ;;
      *) continue ;;
    esac
    [ -z "$nvmem" ] || fail "Ambiguous SDAM2 device"
    nvmem=$dev/nvmem
  done
  # Some Android kernels hide the nvmem node. The EFI always checks the
  # header, ownership, peripheral identity and current record before writing.
  record=
  if [ -r "$nvmem" ]; then
    record=$(dd if="$nvmem" bs=1 skip=184 count=2 2>/dev/null | od -An -tx1 | tr -d '[:space:]')
  fi
  case "$record" in
    0000|d42b|d52a|d629|d728) ;;
    "") echo "SDAM2 unavailable in Android. The picker will validate the cell at boot." >&2 ;;
    *) fail "Unknown SDAM2 preference record" ;;
  esac
fi

mnt=$(mktemp -d /mnt/baldur-picker.XXXXXXXX)
mounted=0
work=
changed=
cleanup() {
  if [ -n "$work" ]; then
    cd "$mnt/EFI/UniXNU"
    for file in $changed; do
      if [ -f "$work/$file.old" ]; then
        mv -f "$work/$file.old" "$file"
      else
        rm -f "$file"
      fi
    done
    rm -rf "$work"
    sync
  fi
  cd /
  if [ "$mounted" = 1 ]; then umount "$mnt"; fi
  rmdir "$mnt"
}
trap cleanup EXIT
access=rw
if [ "$action" = read ]; then access=ro; fi
mount -t vfat -o "$access" /dev/block/by-name/macos_esp "$mnt"
mounted=1
cd "$mnt/EFI/UniXNU"
if [ "$action" = read ]; then
  cp unixnu.toml "$stage/original.toml"
  chmod 644 "$stage/original.toml"
  exit 0
fi

mkdir .baldur-update || fail "Picker update already in progress"
work=$mnt/EFI/UniXNU/.baldur-update
mkdir "$work/Drivers"
suffix=.pre_$mode.bak
marker=baldur_pref.cfg
printf '%s\n' TB323FU-SDAM2-v1 > "$stage/$marker"
files="Drivers/menu_assets.rgb Drivers/BaldurBootGui.efi"
if [ "$action" = install ]; then
  cmp -s unixnu.toml "$stage/original.toml" || fail "unixnu.toml changed during install"
  if [ "$remember" = 1 ] && [ -e "$marker" ]; then
    cmp -s "$marker" "$stage/$marker" || fail "Unknown $marker, kept original"
  fi

  # Commit the first-install backup last via the TOML file. Upgrades keep it.
  if [ ! -f "unixnu.toml$suffix" ]; then
    for file in $files "$marker" unixnu.toml; do
      if [ -f "$file" ]; then
        cp "$file" "$work/backup"
        cmp -s "$file" "$work/backup" || fail "Backup mismatch: $file"
        mv -f "$work/backup" "$file$suffix"
      fi
    done
  fi
  if [ "$remember" = 1 ]; then files="$files $marker"; fi
  files="$files unixnu.toml"
  for file in $files; do
    cp "$stage/${file##*/}" "$work/$file"
  done
  verify() {
    actual=$(sha256sum "$1")
    [ "${actual%% *}" = "$2" ] || fail "SHA-256 mismatch: $1"
  }
  verify "$work/Drivers/BaldurBootGui.efi" "$5"
  verify "$work/Drivers/menu_assets.rgb" "$6"
  verify "$work/unixnu.toml" "$7"
  if [ "$remember" = 1 ]; then cmp -s "$stage/$marker" "$work/$marker"; fi
else
  [ -f "unixnu.toml$suffix" ] || fail "Missing original unixnu.toml$suffix"
  files="unixnu.toml $files"
  if cmp -s "$marker" "$stage/$marker"; then files="$files $marker"; fi
  for file in $files; do
    backup=$file$suffix
    if [ "$mode" = otg_gui ] && [ "$file" = Drivers/BaldurBootGui.efi ] && [ ! -f "$backup" ]; then
      backup=$file.bak
    fi
    if [ -f "$backup" ]; then
      cp "$backup" "$work/$file"
      cmp -s "$backup" "$work/$file" || fail "Restore mismatch: $file"
    fi
  done
fi

sync
for file in $files; do
  if [ -f "$file" ]; then mv "$file" "$work/$file.old"; fi
  changed="$file $changed"
  if [ -f "$work/$file" ]; then mv "$work/$file" "$file"; fi
done
sync
changed=
ANDROID
}

deploy_picker() (
  local mode=$1 stage tmp
  local efi="$SCRIPT_DIR/BaldurBootGui.efi" assets="$SCRIPT_DIR/src/menu_assets.rgb"
  if [[ $ACTION == install ]]; then
    [[ -s $efi && -s $assets ]] || { echo "Missing EFI or RGB assets" >&2; exit 1; }
    [[ $(wc -c < "$assets") -eq 24206562 ]] || { echo "Invalid menu_assets.rgb size" >&2; exit 1; }
  fi
  tmp=$(mktemp -d)
  trap 'rm -rf "$tmp"' EXIT
  stage=$(adb shell 'mktemp -d /data/local/tmp/baldur-picker.XXXXXXXX' | tr -d '\r\n')
  [[ $stage =~ ^/data/local/tmp/baldur-picker\.[a-zA-Z0-9]{8}$ ]] || exit 1
  trap 'rm -rf "$tmp"; adb shell "rm -rf $stage"' EXIT
  if [[ $ACTION == uninstall ]]; then
    picker_esp uninstall
    exit
  fi
  picker_esp read
  adb pull "$stage/original.toml" "$tmp/original.toml" >/dev/null
  python3 - "$tmp/original.toml" "$tmp/unixnu.toml" "$mode" <<'PY'
import pathlib, re, sys

src = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8")
tables = re.split(r'(?m)(?=^[ \t]*\[)', src)
for i, table in enumerate(tables):
    if re.match(r'^[ \t]*\[boot\]', table):
        tables[i] = re.sub(r'(?m)^([ \t]*timeout[ \t]*=[ \t]*)\d+', r'\g<1>0', table, count=1)

# Only the two unmodified action entries from pack-baldur-esp.py duplicate
# the picker. Preserve custom entries, comments and following tables.
if sys.argv[3] == 'gui' and re.search(r'(?m)^id\s*=\s*"macos"\s*$', src):
    stock = {
        '[[entry]]\nid = "android"\ntitle = "Restart to Android"\ntype = "action"\naction = "reset"',
        '[[entry]]\nid = "shutdown"\ntitle = "Shutdown"\ntype = "action"\naction = "shutdown"',
    }
    tables = [table for table in tables if table.rstrip() not in stock]
txt = ''.join(tables)

if 'Drivers/BaldurBootGui.efi' not in txt:
    anchor = '[[driver]]\npath = "Drivers/BaldurButtonsDxe.efi"\nconnect = true\n'
    driver = '[[driver]]\npath = "Drivers/BaldurBootGui.efi"\nconnect = false\n'
    if anchor in txt:
        txt = txt.replace(anchor, anchor + driver, 1)
    elif '[[entry]]' in txt:
        txt = txt.replace('[[entry]]', driver + '[[entry]]', 1)
    else:
        sys.exit("Missing UniXNU boot entries")
pathlib.Path(sys.argv[2]).write_text(txt, encoding="utf-8")
PY

  local file hashes=()
  for file in "$efi" "$assets" "$tmp/unixnu.toml"; do
    hashes+=("$(shasum -a 256 "$file" | awk '{print $1}')")
    adb push "$file" "$stage/${file##*/}" >/dev/null
  done
  picker_esp install "${hashes[@]}"
  echo "Verified BaldurBootGui.efi, menu_assets.rgb and unixnu.toml (SHA-256)."
)
