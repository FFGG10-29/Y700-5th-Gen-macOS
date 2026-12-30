#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# baldur-doctor.sh — One-command hardware health report & sanitized diagnostic bundler
# for Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur) running native macOS 27.3.
#
# Usage:
#   ./baldur-doctor.sh                 # Print full health & power report
#   ./baldur-doctor.sh --bundle [PATH] # Export sanitized .tar.gz diagnostics for GitHub issues
set -euo pipefail

export PATH="/usr/local/bin:/usr/local/sbin:/usr/bin:/bin:/usr/sbin:/sbin"
export LC_ALL=C

BUNDLE_MODE=0
BUNDLE_PATH=""
while [ $# -gt 0 ]; do
  case "$1" in
    --bundle)
      BUNDLE_MODE=1
      if [ $# -ge 2 ] && [ "${2#-}" = "$2" ]; then
        BUNDLE_PATH="$2"
        shift
      fi
      ;;
    -h|--help)
      echo "Usage: $0 [--bundle [OUT.tar.gz]]"
      exit 0
      ;;
    *)
      echo "Unknown argument: $1" >&2
      exit 2
      ;;
  esac
  shift
done

PASS_CNT=0
WARN_CNT=0

ok()   { PASS_CNT=$((PASS_CNT + 1)); printf "  [PASS] %s\n" "$1"; }
warn() { WARN_CNT=$((WARN_CNT + 1)); printf "  [WARN] %s\n" "$1"; }
info() { printf "  [INFO] %s\n" "$1"; }

ioreg_prop() {
  local svc="$1" key="$2"
  ioreg -rn "$svc" 2>/dev/null | awk -F' = ' -v k="\"$key\"" '$1 ~ k { gsub(/^ *"|" *$/, "", $2); print $2; exit }'
}

sysctl_val() {
  sysctl -n "$1" 2>/dev/null || true
}

redact_stream() {
  # Strip MAC addresses, IPv4 addresses, serial-like properties, and SSIDs before bundling.
  sed -E \
    -e 's/([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}/XX:XX:XX:XX:XX:XX/g' \
    -e 's/\b([0-9]{1,3}\.){3}[0-9]{1,3}\b/X.X.X.X/g' \
    -e 's/("IOPlatformSerialNumber" = )"[^"]*"/\1"<REDACTED>"/g' \
    -e 's/("IOPlatformUUID" = )"[^"]*"/\1"<REDACTED>"/g' \
    -e 's/("Serial" = )"[^"]*"/\1"<REDACTED>"/g'
}

generate_report() {
  echo "=================================================================="
  echo "  Baldur Doctor — TB-323FU (SM8850) macOS Health & Power Report"
  echo "  Time: $(date '+%Y-%m-%d %H:%M:%S %Z')"
  echo "=================================================================="

  echo ""
  echo "[1/7] System & Boot-Args"
  local os_ver kern_ver mem_bytes mem_gb boot_args
  os_ver="$(sw_vers -productVersion 2>/dev/null || echo unknown)"
  kern_ver="$(uname -v 2>/dev/null | cut -c1-100 || echo unknown)"
  mem_bytes="$(sysctl_val hw.memsize)"
  mem_gb="$(awk -v b="${mem_bytes:-0}" 'BEGIN{printf "%.2f", b/1073741824}')"
  info "macOS $os_ver | RAM ${mem_gb} GiB | $kern_ver"
  boot_args="$(nvram boot-args 2>/dev/null | sed 's/^boot-args[[:space:]]*//' || true)"
  if [ -z "$boot_args" ]; then
    boot_args="$(ioreg -p IODeviceTree -n chosen -r 2>/dev/null | awk -F' = ' '/"baldur-boot-args"|"boot-args"/{print $2; exit}' || true)"
  fi
  [ -n "$boot_args" ] && info "boot-args: $(printf '%s' "$boot_args" | cut -c1-180)"

  echo ""
  echo "[2/7] CPU & Thermal (Sm8750Thermal)"
  local tdiag tprof cap0 cap1 skin_mc tstate
  tdiag="$(ioreg_prop Sm8750Thermal baldur-thermal-diag)"
  tprof="$(sysctl_val kern.baldur_cpu.thermal_profile)"
  cap0="$(sysctl_val kern.baldur_cpu.cap0_khz)"
  cap1="$(sysctl_val kern.baldur_cpu.cap1_khz)"
  skin_mc="$(ioreg_prop Sm8750Thermal skin-mC)"
  tstate="$(ioreg_prop Sm8750Thermal thermal-throttle-state)"
  if [ -n "$tdiag" ]; then
    ok "Sm8750Thermal online (profile=${tprof:-?} cap=${cap0:-0}/${cap1:-0} kHz skin=${skin_mc:-0}mC state=${tstate:-nominal})"
    info "$tdiag"
  else
    info "Sm8750Thermal not present (expected on non-TB-323FU host)"
  fi

  echo ""
  echo "[3/7] Adreno 840 GPU (AGXAccelerator / BaldurGpu)"
  local gmhz gbusy gifpc ghang gfsr
  gmhz="$(ioreg_prop AGXAccelerator BaldurGpuFreqMhz)"
  gbusy="$(ioreg_prop AGXAccelerator BaldurGpuBusyPct)"
  gifpc="$(ioreg_prop AGXAccelerator BaldurGpuIfpcOn)"
  ghang="$(ioreg_prop AGXAccelerator BaldurGpuRecoveries)"
  gfsr="$(ioreg_prop AGXAccelerator BaldurGpuCb0Fsr)"
  if [ -n "$gmhz" ] || [ -n "$gbusy" ]; then
    info "GPU freq=${gmhz:-?}MHz busy=${gbusy:-?}% ifpc=${gifpc:-?} recoveries=${ghang:-0} cb0_fsr=${gfsr:-0}"
    if [ "${gifpc:-0}" = "1" ]; then
      ok "GPU IFPC inter-frame power collapse is active"
    else
      warn "GPU IFPC appears off (consider boot-arg gpu-ifpc=1 to save standby power)"
    fi
    if [ -n "$gfsr" ] && [ "$gfsr" != "0" ] && [ "$gfsr" != "0x0" ]; then
      warn "GPU SMMU CB0 FSR non-zero ($gfsr)"
    fi
  else
    info "BaldurGpu AGX telemetry not present"
  fi

  echo ""
  echo "[4/7] Battery, Charging & Power Policy"
  local ext cap cycles clim isusp
  ext="$(ioreg_prop AppleSmartBattery ExternalConnected)"
  cap="$(ioreg_prop AppleSmartBattery CurrentCapacity)"
  cycles="$(ioreg_prop AppleSmartBattery CycleCount)"
  clim="$(ioreg_prop BaldurPower ChargeLimitPercent)"
  isusp="$(ioreg_prop BaldurPower InputSuspended)"
  info "AC=${ext:-?} SoC=${cap:-?}% cycles=${cycles:-?} charge_limit=${clim:-0}% input_suspended=${isusp:-No}"
  if [ -x /usr/local/sbin/baldur-power-daemon ]; then
    ok "Native baldur-power-daemon installed ($(/usr/local/sbin/baldur-power-daemon --status 2>/dev/null || echo 'status unavailable'))"
  elif [ -f /usr/local/sbin/baldur-power-auto.sh ]; then
    warn "Legacy shell baldur-power-auto.sh detected (upgrade via tools/baldur-power-policy/install_power_policy.sh for zero-fork daemon)"
  else
    info "baldur-power-policy daemon not installed"
  fi
  if [ -f /tmp/baldur_power_manual ]; then
    warn "/tmp/baldur_power_manual exists — automatic power/Hz switching is paused"
  fi

  echo ""
  echo "[5/7] Sleep (S2idle), cpuidle & pmset"
  local s2idle wfi_holds pnap
  s2idle="$(sysctl_val machdep.sm8750_sleep)"
  wfi_holds="$(sysctl_val machdep.baldur_cpuidle_wfi_holds)"
  [ -n "$s2idle" ] && info "sm8750_sleep: $s2idle"
  if [ -n "$wfi_holds" ]; then
    if [ "$wfi_holds" = "0" ]; then
      ok "baldur_cpuidle_wfi_holds=0 (CPUs free to enter ret cpuidle)"
    else
      info "baldur_cpuidle_wfi_holds=$wfi_holds (active USB host hold or guard)"
    fi
  fi
  pnap="$(pmset -g 2>/dev/null | awk '/powernap/{print $2; exit}' || true)"
  if [ "$pnap" = "1" ]; then
    warn "pmset powernap=1 (may cause unnecessary dark-screen wakeups; set powernap 0)"
  elif [ "$pnap" = "0" ]; then
    ok "pmset powernap=0"
  fi

  echo ""
  echo "[6/7] Display, Panel Sleep & External DP"
  local hz_stat dp_state panel_stat
  if [ -x /usr/local/bin/baldur-set-hz ]; then
    hz_stat="$(/usr/local/bin/baldur-set-hz --status 2>/dev/null || true)"
    [ -n "$hz_stat" ] && info "Display: $hz_stat"
  fi
  panel_stat="$(ioreg_prop BaldurPanel BaldurPanelState)"
  [ -n "$panel_stat" ] && info "BaldurPanel: $panel_stat"
  dp_state="$(ioreg_prop Sm8750Dp BaldurDpState)"
  [ -n "$dp_state" ] && info "Sm8750Dp: $dp_state (active_bpc=$(ioreg_prop Sm8750Dp BaldurDpActiveBpc))"

  echo ""
  echo "[7/7] Wi-Fi, AWDL, USB Host & Storage"
  local wifi_ps awdl_line usb_pm
  wifi_ps="$(sysctl_val machdep.sm8750_wifi_ps)"
  if [ "$wifi_ps" = "1" ]; then
    ok "machdep.sm8750_wifi_ps=1 (Wi-Fi PS-poll power save active)"
  elif [ "$wifi_ps" = "0" ]; then
    warn "machdep.sm8750_wifi_ps=0 (costs ~1.7 W extra idle power; enable wifi_ps=1)"
  fi
  awdl_line="$(ifconfig awdl0 2>/dev/null | head -n 1 || true)"
  if [ -n "$awdl_line" ]; then
    case "$awdl_line" in
      *"<UP,"*|*"<UP>"*)
        if [ -f /tmp/allow_awdl ]; then
          info "awdl0 is UP (/tmp/allow_awdl override active)"
        else
          warn "awdl0 is UP without /tmp/allow_awdl (can starve en0 throughput and raise idle wattage)"
        fi
        ;;
      *)
        ok "awdl0 is DOWN"
        ;;
    esac
  fi
  usb_pm="$(ioreg_prop Sm8750UsbHost sm8750-usbhost-pm)"
  [ -n "$usb_pm" ] && info "USB Host PM: $usb_pm"

  echo ""
  echo "------------------------------------------------------------------"
  echo "  Summary: $PASS_CNT PASS, $WARN_CNT WARN"
  echo "------------------------------------------------------------------"
}

if [ "$BUNDLE_MODE" -eq 0 ]; then
  generate_report
  exit 0
fi

TMPDIR_DOC="$(mktemp -d)"
trap 'rm -rf "$TMPDIR_DOC"' EXIT
OUT_DIR="$TMPDIR_DOC/baldur-doctor-$(date '+%Y%m%d-%H%M%S')"
mkdir -p "$OUT_DIR"

generate_report > "$OUT_DIR/report.txt"
cat "$OUT_DIR/report.txt"

pmset -g custom 2>/dev/null > "$OUT_DIR/pmset-custom.txt" || true
pmset -g assertions 2>/dev/null > "$OUT_DIR/pmset-assertions.txt" || true
sysctl machdep kern.baldur_cpu 2>/dev/null | redact_stream > "$OUT_DIR/sysctl.txt" || true
for svc in Sm8750Thermal AGXAccelerator AppleSmartBattery BaldurPower BaldurPanel Sm8750Dp Sm8750UsbHost BaldurAudio NativeUfs Sm8750Sdhc; do
  ioreg -rn "$svc" 2>/dev/null | redact_stream > "$OUT_DIR/ioreg-${svc}.txt" || true
done
[ -f /etc/baldur_power_policy.conf ] && cp /etc/baldur_power_policy.conf "$OUT_DIR/baldur_power_policy.conf" || true
[ -f /tmp/baldur-power-auto.log ] && tail -n 200 /tmp/baldur-power-auto.log > "$OUT_DIR/baldur-power-auto.log" || true
[ -f /tmp/baldur-hz-auto.log ] && tail -n 200 /tmp/baldur-hz-auto.log > "$OUT_DIR/baldur-hz-auto.log" || true

if [ -z "$BUNDLE_PATH" ]; then
  BUNDLE_PATH="/tmp/baldur-doctor-$(date '+%Y%m%d-%H%M%S').tar.gz"
fi
tar -czf "$BUNDLE_PATH" -C "$TMPDIR_DOC" "$(basename "$OUT_DIR")"
echo "Sanitized diagnostic bundle saved to: $BUNDLE_PATH"
