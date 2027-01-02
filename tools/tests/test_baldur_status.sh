#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host unit tests for tools/baldur-status/baldur-status.5s.sh and baldur-hz-click.sh.
set -euo pipefail

REPO_ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
STATUS_SCRIPT="$REPO_ROOT/tools/baldur-status/baldur-status.5s.sh"
CLICK_SCRIPT="$REPO_ROOT/tools/baldur-status/baldur-hz-click.sh"

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

assert_contains() {
  local haystack="$1" needle="$2" desc="$3"
  case "$haystack" in
    *"$needle"*) ;;
    *) fail "$desc (missing: $needle)" ;;
  esac
}

# 1. Static check: no eval in baldur-status.5s.sh
if grep -Eq '(^|[[:space:];|&])eval([[:space:]]|$)' "$STATUS_SCRIPT"; then
  fail "baldur-status.5s.sh still contains eval"
fi

# Helper: build a mock PATH directory with standard utilities + stubbed macOS tools
make_mock_env() {
  local dir="$1"
  mkdir -p "$dir/bin"
  # Symlink core POSIX utilities needed by the script so PATH can be isolated
  for util in awk sed cat date rm uname df stat; do
    local p
    p="$(command -v "$util")"
    ln -sf "$p" "$dir/bin/$util"
  done
}

# 2. Test sleep-skip for ObjC baldur-set-hz format ("STATE ASLEEP ...")
run_sleep_test() {
  local name="$1"
  local status_payload="$2"
  local case_dir="$TMP_DIR/$name"
  make_mock_env "$case_dir"

  cat > "$case_dir/baldur-set-hz" <<EOF
#!/bin/sh
if [ "\${1:-}" = "--status" ]; then
  printf '%s\n' "$status_payload"
  exit 0
fi
printf 'CURRENT 1520x952 (px 3040x1904) @ 120.0Hz\n'
EOF
  chmod +x "$case_dir/baldur-set-hz"

  cat > "$case_dir/bin/ioreg" <<EOF
#!/bin/sh
touch "$case_dir/ioreg_was_called"
exit 0
EOF
  chmod +x "$case_dir/bin/ioreg"

  local out
  out="$(BALDUR_STATUS_PATH="$case_dir/bin" \
    BALDUR_SET_HZ="$case_dir/baldur-set-hz" \
    BALDUR_STATUS_NET_STATE="$case_dir/net.state" \
    BALDUR_STATUS_HZ_CACHE="$case_dir/hz.cache" \
    BALDUR_POWER_MANUAL_FLAG="$case_dir/manual" \
    bash "$STATUS_SCRIPT")"

  assert_contains "$out" "Baldur | 息屏" "$name should print asleep status"
  if [ -e "$case_dir/ioreg_was_called" ]; then
    fail "$name should skip heavy ioreg polling while asleep"
  fi
}

run_sleep_test "sleep_objc" "STATE ASLEEP CURRENT 1520x952 @ 120.0Hz IDLE 15.00s AC=No LPM=0"
run_sleep_test "sleep_jxa" "$(printf 'DISPLAY_ASLEEP=1\nCURRENT_HZ=90.0\nMODE=1520x952 (px 3040x1904)')"

# 3. Test awake telemetry parsing + shell-injection resistance (no eval)
run_awake_test() {
  local name="$1"
  local status_payload="$2"
  local ext_val="$3"
  local case_dir="$TMP_DIR/$name"
  local pwn_file="$case_dir/pwned"
  make_mock_env "$case_dir"

  cat > "$case_dir/baldur-set-hz" <<EOF
#!/bin/sh
if [ "\${1:-}" = "--status" ]; then
  printf '%s\n' "$status_payload"
  exit 0
fi
printf 'CURRENT 1520x952 (px 3040x1904) @ 120.0Hz\n'
EOF
  chmod +x "$case_dir/baldur-set-hz"

  cat > "$case_dir/bin/ioreg" <<EOF
#!/bin/sh
case "\${2:-}" in
  AppleSmartBattery)
    cat <<'BAT'
    "ExternalConnected" = ${ext_val}
    "CurrentCapacity" = 82
    "Voltage" = 4120
    "InstantAmperage" = 18446744073709549616
    "PowerTelemetryData" = {"SystemLoad"=8500,"SystemPowerIn"=12000,"BatteryPower"=18446744073709543616}
    "BatteryData" = {"Temperature"=3250,"AvgTimeToEmpty"=245}
BAT
    ;;
  Sm8750Thermal)
    cat <<'THM'
    "cpu0-current-mhz" = 1800
    "cpu1-current-mhz" = 2950
    "cpu0-temp-deci-c" = 480
    "cpu1-temp-deci-c" = 540
    "gpu-temp-deci-c" = 510
    "ddr-temp-deci-c" = 430
    "skin-mC" = 36500
    "cpu-speed-limit" = 95
    "thermal-throttle-state" = "\$(touch ${pwn_file});warm"
THM
    ;;
  AGXAccelerator)
    cat <<'GPU'
    "BaldurGpuBusyPct" = 37
    "BaldurGpuFreqMhz" = 680
GPU
    ;;
esac
EOF
  chmod +x "$case_dir/bin/ioreg"

  cat > "$case_dir/bin/sysctl" <<'EOF'
#!/bin/sh
case "${2:-}" in
  kern.baldur_cpu.thermal_profile) echo 1 ;;
  hw.ncpu) echo 8 ;;
  vm.loadavg) echo "{ 1.25 0.90 0.75 }" ;;
  hw.memsize) echo 8589934592 ;;
  vm.swapusage) echo "total = 1024.00M  used = 128.00M  free = 896.00M" ;;
  kern.boottime) echo "{ sec = 1700000000, usec = 0 }" ;;
esac
EOF
  chmod +x "$case_dir/bin/sysctl"

  cat > "$case_dir/bin/ps" <<'EOF'
#!/bin/sh
printf '%%CPU\n40.0\n40.0\n'
EOF
  chmod +x "$case_dir/bin/ps"

  cat > "$case_dir/bin/vm_stat" <<'EOF'
#!/bin/sh
cat <<'VM'
Mach Virtual Memory Statistics: (page size of 16384 bytes)
Pages active:                           131072.
Pages wired down:                        65536.
Pages occupied by compressor:            65536.
VM
EOF
  chmod +x "$case_dir/bin/vm_stat"

  cat > "$case_dir/bin/netstat" <<'EOF'
#!/bin/sh
printf 'Name Mtu Network Address Ipkts Ierrs Ibytes Opkts Oerrs Obytes Coll\n'
printf 'en0 1500 <Link#1> aa:bb:cc:dd:ee:ff 100 0 204800 50 0 102400 0\n'
EOF
  chmod +x "$case_dir/bin/netstat"

  cat > "$case_dir/bin/ipconfig" <<'EOF'
#!/bin/sh
echo "192.168.1.42"
EOF
  chmod +x "$case_dir/bin/ipconfig"

  cat > "$case_dir/bin/sw_vers" <<'EOF'
#!/bin/sh
echo "27.3"
EOF
  chmod +x "$case_dir/bin/sw_vers"

  local out
  out="$(BALDUR_STATUS_PATH="$case_dir/bin" \
    BALDUR_SET_HZ="$case_dir/baldur-set-hz" \
    BALDUR_STATUS_NET_STATE="$case_dir/net.state" \
    BALDUR_STATUS_HZ_CACHE="$case_dir/hz.cache" \
    BALDUR_POWER_MANUAL_FLAG="$case_dir/manual" \
    bash "$STATUS_SCRIPT")"

  if [ -e "$pwn_file" ]; then
    fail "$name executed shell metacharacters from ioreg output!"
  fi
  if [ "$ext_val" = "Yes" ]; then
    assert_contains "$out" "🔌 8.5W · 54°C · 50%" "$name AC menu bar title"
    assert_contains "$out" "电源供电 · 82%" "$name AC label"
  else
    assert_contains "$out" "⚡ 8.5W · 54°C · 50%" "$name battery menu bar title"
    assert_contains "$out" "电池供电 · 82%" "$name battery label"
  fi
  assert_contains "$out" "Adreno 840v2 · 680 MHz · 占用 37% · 51°C" "$name GPU telemetry"
  assert_contains "$out" "3040x1904@${4:-120}Hz" "$name display mode"
  assert_contains "$out" "温控限频" "$name non-nominal throttle state"
}

run_awake_test "awake_jxa_battery" "$(printf 'DISPLAY_ASLEEP=0\nCURRENT_HZ=90.0\nMODE=1520x952 (px 3040x1904)')" "No" 90
run_awake_test "awake_objc_ac" "STATE AWAKE CURRENT 1520x952 @ 120.0Hz IDLE 0.50s AC=Yes LPM=0" "Yes"

# 4. Degraded / empty telemetry under set -u (no unbound variable crashes)
DEGRADED_DIR="$TMP_DIR/degraded"
make_mock_env "$DEGRADED_DIR"
for stub in ioreg sysctl ps vm_stat netstat ipconfig sw_vers; do
  printf '#!/bin/sh\nexit 1\n' > "$DEGRADED_DIR/bin/$stub"
  chmod +x "$DEGRADED_DIR/bin/$stub"
done
DEGRADED_OUT="$(BALDUR_STATUS_PATH="$DEGRADED_DIR/bin" \
  BALDUR_SET_HZ="$DEGRADED_DIR/nonexistent-baldur-set-hz" \
  BALDUR_STATUS_NET_STATE="$DEGRADED_DIR/net.state" \
  BALDUR_STATUS_HZ_CACHE="$DEGRADED_DIR/hz.cache" \
  BALDUR_POWER_MANUAL_FLAG="$DEGRADED_DIR/manual" \
  bash "$STATUS_SCRIPT")"
assert_contains "$DEGRADED_OUT" "⚡ 0.0W · 0°C · 0%" "degraded telemetry defaults"

assert_contains "$DEGRADED_OUT" "?@?Hz" "missing helper must not fabricate a 120 Hz reading"

# 5. baldur-hz-click.sh validates missing/empty argument
set +e
CLICK_ERR="$(sh "$CLICK_SCRIPT" 2>&1)"
CLICK_RC=$?
set -e
[ "$CLICK_RC" -eq 2 ] || fail "baldur-hz-click.sh with no args returned $CLICK_RC (expected 2)"
assert_contains "$CLICK_ERR" "Usage:" "baldur-hz-click.sh usage message"

echo "PASS: baldur-status host tests (sleep-skip STATE ASLEEP & DISPLAY_ASLEEP=1, safe read parsing, degraded defaults, hz-click arg validation)"
