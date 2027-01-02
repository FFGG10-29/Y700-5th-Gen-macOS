#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Execute the real device-side installer with a directory in place of the ESP.
set -euo pipefail
cd "$(dirname "$0")/.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
export SIM="$out"
# Capture the heredoc locally. No adb, root, mounts or block devices.
adb() { cat > "$out/remote"; }
source ./deploy_picker.sh
guard_hash=test stage=stage mode=gui REMEMBER=0 picker_esp install
mkdir -p "$out/stage" "$out/mnt"
cp ksu_module/dualboot_bootmenu/{service.sh,module.prop} "$out/stage/"
sed -e "s|/data/adb/|$out/|g" -e 's/bootctl/mockbootctl/g' \
  ksu_module/dualboot_bootmenu/baldur-arm-once.sh > "$out/stage/baldur-arm-once.sh"
cat > "$out/picker" <<'MOCK'
getprop() { echo _a; }
mockbootctl() {
  if [ "$FAULT" = unknown ]; then return 1; fi
  cat "$SIM/next"
}
mount() {
  [ -d "$SIM/baldur-arm-once.lock" ] && [ "$(cat "$SIM/next")" = 0 ] || exit 2
  echo mount >> "$SIM/calls"
  command mv "$SIM/EFI" "$6/EFI"
}
umount() {
  [ -d "$SIM/baldur-arm-once.lock" ] || exit 2
  command mv "$1/EFI" "$SIM/EFI"
}
mv() {
  if [ "$1" = "$SIM/baldur-arm-once.lock/new" ]; then
    case "$FAULT" in publish|restore) return 1 ;; esac
  fi
  if [ "$FAULT" = restore ] && [ "$1" = -f ] && [ "$2" = "$work/unixnu.toml.old" ]; then return 1; fi
  command mv "$@"
  if [ "$FAULT" = interrupt ] && [ "$1" = unixnu.toml ]; then kill -TERM "$$"; fi
}
service() {
  [ -d "$SIM/baldur-arm-once.lock" ] || exit 2
  if [ "$3" = 1 ]; then
    [ "$FAULT" != unknown ] || return 1
    printf "Result: Parcel(\t00000000 0000000%s   '........')\n" "$(cat "$SIM/next")"
    return 0
  fi
  echo "slot $5" >> "$SIM/calls"
  if [ "$5" = 1 ]; then
    [ -f "$SIM/dualboot_bootmenu_disable" ] && [ -d "$SIM/EFI" ] || exit 2
    cmp "$SIM/stage/service.sh" "$SIM/modules/dualboot_bootmenu/service.sh" || exit 2
    if sh "$SIM/stage/baldur-arm-once.sh" --menu > "$SIM/contender" 2>&1; then exit 2; fi
    grep -q 'Cannot acquire' "$SIM/contender" || exit 2
  fi
  if [ "$FAULT" != stuck ]; then echo "$5" > "$SIM/next"; fi
}
sync() { :; }
blockdev() { :; }
MOCK
sed -e "s|/data/adb/|$out/|g" -e "s|/mnt/|$out/mnt/|g" \
    -e "s|/dev/block/by-name/macos_esp|$out/esp|g" "$out/remote" >> "$out/picker"
if grep -Eq '/data/adb/|/dev/block/' "$out/picker"; then exit 1; fi
cat > "$out/baldur-set-tries1" <<'MOCK'
#!/bin/sh
case "$1 $2" in
  '--check-b-slot --require-sync') echo /dev/block/sdg ;;
  '/dev/block/sdg --dry') echo 'DRY RUN OK' ;;
  '/dev/block/sdg ') [ "$FAULT" != arm ] || exit 1; echo 'SET_TRIES1_OK!' ;;
  *) exit 1 ;;
esac
MOCK
chmod +x "$out/baldur-set-tries1"
for file in unixnu.toml menu_assets.rgb BaldurBootGui.efi; do echo new > "$out/stage/$file"; done
echo original > "$out/stage/original.toml"
hash() { sha256sum "$out/stage/$1" | awk '{print $1}'; }
guard=$(hash baldur-arm-once.sh)
payload=$(hash unixnu.toml)
prop=$(hash module.prop)
svc=$(hash service.sh)
module="$out/modules/dualboot_bootmenu"
esp="$out/EFI/UniXNU"
export FAULT
run_picker() {
  sh "$out/picker" "$guard" "$out/stage" gui 0 "$1" "$payload" "$payload" "$payload" "$prop" "$svc" > "$out/log" 2>&1
}
for FAULT in unknown stuck bad-hash disable remove interrupt publish arm ok restore; do
  rm -rf "$out/EFI" "$out/modules"
  rm -f "$out/dualboot_bootmenu_disable"
  mkdir -p "$module" "$esp/Drivers"
  echo old > "$module/service.sh"
  case "$FAULT" in disable|remove) touch "$module/$FAULT" ;; esac
  echo original > "$esp/unixnu.toml"
  echo 1 > "$out/next"
  : > "$out/calls"
  svc=$(hash service.sh)
  if [ "$FAULT" = bad-hash ]; then svc=wrong; fi
  if [ "$FAULT" = ok ]; then
    run_picker install
    grep -q '^ARMED_OK:' "$out/log"
    [ ! -e "$out/dualboot_bootmenu_disable" ]
    [ "$(cat "$out/next")" = 1 ]
    run_picker uninstall
    [ ! -d "$module" ]
    [ "$(cat "$esp/unixnu.toml")" = original ]
    [ "$(cat "$out/next")" = 0 ]
  else
    if run_picker install || grep -q '^ARMED_OK:' "$out/log"; then exit 1; fi
    case "$FAULT" in
      restore)
        grep -q 'Cleanup incomplete' "$out/log"
        [ -d "$out/baldur-arm-once.lock" ]
        [ "$(cat "$esp/.baldur-update/unixnu.toml.old")" = original ]
        [ "$(cat "$module/service.sh")" = old ]
        echo "PASS: failed restore retained the lock and original file"
        continue ;;
      arm)
        grep -q ROLLBACK_CONFIRMED "$out/log"
        [ "$(cat "$esp/unixnu.toml")" = new ]
        cmp "$module/service.sh" "$out/stage/service.sh"
        [ -f "$out/dualboot_bootmenu_disable" ] && [ "$(cat "$out/next")" = 0 ] || exit 1 ;;
      *)
        [ "$(cat "$esp/unixnu.toml")" = original ]
        [ "$(cat "$module/service.sh")" = old ]
        case "$FAULT" in
          publish|interrupt)
            [ -f "$out/dualboot_bootmenu_disable" ]
            [ "$(cat "$out/next")" = 0 ] ;;
          disable|remove)
            [ -e "$module/$FAULT" ]
            grep -q 'Resolve its state' "$out/log"
            [ ! -s "$out/calls" ] ;;
          *) if grep -q mount "$out/calls"; then exit 1; fi ;;
        esac ;;
    esac
  fi
  [ ! -e "$out/baldur-arm-once.lock" ]
  echo "PASS: menu deployment $FAULT"
done
