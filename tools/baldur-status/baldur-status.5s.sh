#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# <bitbar.title>BaldurStatus</bitbar.title>
# <bitbar.version>v1.1</bitbar.version>
# <bitbar.author>Y700 Gen5 macOS Community</bitbar.author>
# <bitbar.desc>Lightweight hardware & wattage monitor for Lenovo Legion Y700 Gen 5 macOS (no top, no Xcode CLT)</bitbar.desc>
# <swiftbar.hideAbout>true</swiftbar.hideAbout>
# <swiftbar.hideRunInTerminal>true</swiftbar.hideRunInTerminal>
# <swiftbar.hideLastUpdated>true</swiftbar.hideLastUpdated>
# <swiftbar.hideDisablePlugin>true</swiftbar.hideDisablePlugin>
# <swiftbar.hideSwiftBar>true</swiftbar.hideSwiftBar>

set -u
export PATH="${BALDUR_STATUS_PATH:-/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin}"
LC_ALL=C

BALDUR_SET_HZ="${BALDUR_SET_HZ:-/usr/local/bin/baldur-set-hz}"
NET_STATE="${BALDUR_STATUS_NET_STATE:-/tmp/baldur_status_net.state}"
MANUAL_FLAG="${BALDUR_POWER_MANUAL_FLAG:-/tmp/baldur_power_manual}"

# Skip heavy 5 s polling (ioreg/ps/vm_stat/netstat) while the built-in display is asleep.
HZ_STATUS=""
if [ -x "$BALDUR_SET_HZ" ]; then
  HZ_STATUS="$("$BALDUR_SET_HZ" --status 2>/dev/null || true)"
  case "$HZ_STATUS" in
    "STATE ASLEEP"*|*"DISPLAY_ASLEEP=1"*)
      echo "Baldur | 息屏"
      echo "---"
      echo "屏幕已休眠，暂停 5 秒遥测轮询以降低待机唤醒"
      exit 0
      ;;
  esac
fi

# --- 1. Battery & Real Hardware Wattage (AppleSmartBattery) ---
EXT="No"; CAP=0; VOLT_MV=0; AMP_MA=0; SYS_MW=0; IN_MW=0; BAT_MW=0; BTEMP_C100=0; TTE=0
IFS=$'\t' read -r EXT CAP VOLT_MV AMP_MA SYS_MW IN_MW BAT_MW BTEMP_C100 TTE <<< "$(ioreg -rn AppleSmartBattery 2>/dev/null | awk '
function s64(v,   tail) {
  if (length(v) >= 19 && substr(v, 1, 10) == "1844674407") {
    tail = substr(v, 11) + 0
    return tail - 3709551616
  }
  return v + 0
}
/"ExternalConnected" =/ { ext = $NF }
/"CurrentCapacity" =/ { cap = $NF + 0 }
/"Voltage" =/ { if (!volt) volt = $NF + 0 }
/"InstantAmperage" =/ { if (!amp_set) { amp = s64($NF); amp_set = 1 } }
/"PowerTelemetryData" =/ {
  if (match($0, /"SystemLoad"=([0-9]+)/)) { s = substr($0, RSTART, RLENGTH); sub(/.*=/, "", s); sys_mw = s + 0 }
  if (match($0, /"SystemPowerIn"=([0-9]+)/)) { s = substr($0, RSTART, RLENGTH); sub(/.*=/, "", s); in_mw = s + 0 }
  if (match($0, /"BatteryPower"=([0-9]+)/)) { s = substr($0, RSTART, RLENGTH); sub(/.*=/, "", s); bat_mw = s64(s) }
}
/"BatteryData" =/ {
  if (match($0, /"Temperature"=([0-9]+)/)) { s = substr($0, RSTART, RLENGTH); sub(/.*=/, "", s); btemp = s + 0 }
  if (match($0, /"AvgTimeToEmpty"=([0-9]+)/)) { s = substr($0, RSTART, RLENGTH); sub(/.*=/, "", s); tte = s + 0 }
}
END {
  gsub(/[\t\r\n]/, "", ext)
  if (ext == "") ext = "No"
  printf "%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\n", ext, cap+0, volt+0, amp+0, sys_mw+0, in_mw+0, bat_mw+0, btemp+0, tte+0
}')"
EXT="${EXT:-No}"
CAP="${CAP:-0}"
VOLT_MV="${VOLT_MV:-0}"
AMP_MA="${AMP_MA:-0}"
SYS_MW="${SYS_MW:-0}"
IN_MW="${IN_MW:-0}"
BAT_MW="${BAT_MW:-0}"
BTEMP_C100="${BTEMP_C100:-0}"
TTE="${TTE:-0}"

# --- 2. CPU / Thermal / GPU (Sm8750Thermal + AGXAccelerator) ---
C0_MHZ=0; C1_MHZ=0; C0_T=0; C1_T=0; GPU_T=0; DDR_T=0; SKIN_MC=0; CPU_LIM=0; TSTATE="nominal"
IFS=$'\t' read -r C0_MHZ C1_MHZ C0_T C1_T GPU_T DDR_T SKIN_MC CPU_LIM TSTATE <<< "$(ioreg -rn Sm8750Thermal 2>/dev/null | awk '
/"cpu0-current-mhz" =/ { c0mhz = $NF + 0 }
/"cpu1-current-mhz" =/ { c1mhz = $NF + 0 }
/"cpu0-temp-deci-c" =/ { c0t = $NF + 0 }
/"cpu1-temp-deci-c" =/ { c1t = $NF + 0 }
/"gpu-temp-deci-c" =/ { gt = $NF + 0 }
/"ddr-temp-deci-c" =/ { dt = $NF + 0 }
/"skin-mC" =/ { skin = $NF + 0 }
/"cpu-speed-limit" =/ { slim = $NF + 0 }
/"thermal-throttle-state" =/ {
  v = $0
  sub(/^.*= */, "", v)
  gsub(/^"|"$|[\t\r\n]/, "", v)
  tstate = v
}
END {
  if (tstate == "") tstate = "nominal"
  printf "%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%s\n", c0mhz+0, c1mhz+0, c0t+0, c1t+0, gt+0, dt+0, skin+0, slim+0, tstate
}')"
C0_MHZ="${C0_MHZ:-0}"
C1_MHZ="${C1_MHZ:-0}"
C0_T="${C0_T:-0}"
C1_T="${C1_T:-0}"
GPU_T="${GPU_T:-0}"
DDR_T="${DDR_T:-0}"
SKIN_MC="${SKIN_MC:-0}"
CPU_LIM="${CPU_LIM:-0}"
TSTATE="${TSTATE:-nominal}"

GPU_BUSY=0; GPU_MHZ=0
IFS=$'\t' read -r GPU_BUSY GPU_MHZ <<< "$(ioreg -rn AGXAccelerator 2>/dev/null | awk '
/"BaldurGpuBusyPct" =/ { gbusy = $NF + 0 }
/"BaldurGpuFreqMhz" =/ { gmhz = $NF + 0 }
END { printf "%d\t%d\n", gbusy+0, gmhz+0 }')"
GPU_BUSY="${GPU_BUSY:-0}"
GPU_MHZ="${GPU_MHZ:-0}"

PROF="$(sysctl -n kern.baldur_cpu.thermal_profile 2>/dev/null || echo 0)"
case "$PROF" in
  1) PROF_NAME="性能 (Perf)" ;;
  2) PROF_NAME="静音 (Quiet)" ;;
  *) PROF_NAME="均衡 (Balanced)" ;;
esac
MANUAL_TAG="自动联动"
[ -f "$MANUAL_FLAG" ] && MANUAL_TAG="手动锁定"

# --- 3. CPU Usage (lightweight ps sum, zero top!) & Load ---
NCPU="$(sysctl -n hw.ncpu 2>/dev/null || echo 8)"
NCPU="${NCPU:-8}"
CPU_PCT="$(ps -A -o %cpu 2>/dev/null | awk -v n="$NCPU" 'NR>1{s+=$1} END{v=(n>0)?s/n:0; if(v>100)v=100; printf "%.0f", v}')"
CPU_PCT="${CPU_PCT:-0}"
LOAD_AVG="$(sysctl -n vm.loadavg 2>/dev/null | awk '{print $2", "$3", "$4}')"
LOAD_AVG="${LOAD_AVG:-0.00, 0.00, 0.00}"

# --- 4. Memory (vm_stat + swap) ---
MEM_TOTAL_B="$(sysctl -n hw.memsize 2>/dev/null || echo 9395240960)"
MEM_TOTAL_B="${MEM_TOTAL_B:-9395240960}"
SWAP_USED="$(sysctl -n vm.swapusage 2>/dev/null | awk '{for(i=1;i<=NF;i++) if($i=="used") print $(i+2)}')"
SWAP_USED="${SWAP_USED:-0M}"
MEM_USED_GB="0.00"; MEM_TOT_GB="0.00"; MEM_PCT="0"; MEM_ACT_GB="0.00"; MEM_WIRED_GB="0.00"; MEM_COMP_GB="0.00"
IFS=$'\t' read -r MEM_USED_GB MEM_TOT_GB MEM_PCT MEM_ACT_GB MEM_WIRED_GB MEM_COMP_GB <<< "$(vm_stat 2>/dev/null | awk -v tot="$MEM_TOTAL_B" '
/page size of/ { ps = $(NF-1) + 0 }
/Pages active:/ { act = $NF + 0 }
/Pages wired down:/ { wired = $NF + 0 }
/Pages occupied by compressor:/ { comp = $NF + 0 }
END {
  used = (act + wired + comp) * ps
  pct = (tot > 0) ? (used * 100.0 / tot) : 0
  printf "%.2f\t%.2f\t%.0f\t%.2f\t%.2f\t%.2f\n", used/1073741824, tot/1073741824, pct, act*ps/1073741824, wired*ps/1073741824, comp*ps/1073741824
}')"
MEM_USED_GB="${MEM_USED_GB:-0.00}"
MEM_TOT_GB="${MEM_TOT_GB:-0.00}"
MEM_PCT="${MEM_PCT:-0}"
MEM_ACT_GB="${MEM_ACT_GB:-0.00}"
MEM_WIRED_GB="${MEM_WIRED_GB:-0.00}"
MEM_COMP_GB="${MEM_COMP_GB:-0.00}"

# --- 5. Real-time Wi-Fi Speed (en0 byte delta) ---
NOW_S="$(date +%s)"
RX_B=0; TX_B=0
read -r RX_B TX_B <<< "$(netstat -ibn -I en0 2>/dev/null | awk '$3 ~ /^<Link#/ {printf "%d %d\n", $7+0, $10+0; exit}')"
RX_B="${RX_B:-0}"; TX_B="${TX_B:-0}"
DOWN_STR="0 KB/s"; NET_UP_STR="0 KB/s"
if [ -f "$NET_STATE" ]; then
  PREV_S=0; PREV_RX=0; PREV_TX=0
  read -r PREV_S PREV_RX PREV_TX < "$NET_STATE" || true
  PREV_S="${PREV_S:-0}"; PREV_RX="${PREV_RX:-0}"; PREV_TX="${PREV_TX:-0}"
  DT=$(( NOW_S - PREV_S ))
  if [ "$DT" -gt 0 ] && [ "$RX_B" -ge "$PREV_RX" ] && [ "$TX_B" -ge "$PREV_TX" ]; then
    DRX=$(( (RX_B - PREV_RX) / DT ))
    DTX=$(( (TX_B - PREV_TX) / DT ))
    DOWN_STR="$(awk -v b="$DRX" 'BEGIN{if(b>=1048576) printf "%.1f MB/s", b/1048576; else printf "%.0f KB/s", b/1024}')"
    NET_UP_STR="$(awk -v b="$DTX" 'BEGIN{if(b>=1048576) printf "%.1f MB/s", b/1048576; else printf "%.0f KB/s", b/1024}')"
  fi
fi
echo "$NOW_S $RX_B $TX_B" > "$NET_STATE"
EN0_IP="$(ipconfig getifaddr en0 2>/dev/null || echo '未连接')"
EN0_IP="${EN0_IP:-未连接}"

# Reuse the JXA status query. Native helpers may only print pixel dimensions without --status.
case "$HZ_STATUS" in
  *CURRENT_HZ=*MODE=*)
    RATE=${HZ_STATUS#*CURRENT_HZ=}
    HZ_LINE="CURRENT ${HZ_STATUS##*MODE=} @ ${RATE%%$'\n'*}Hz" ;;
  *) HZ_LINE="$("$BALDUR_SET_HZ" 2>/dev/null || true)" ;;
esac
DISP_PX="$(echo "$HZ_LINE" | sed -n 's/.*px \([0-9]*x[0-9]*\).*/\1/p')"
DISP_HZ="$(echo "$HZ_LINE" | sed -n 's/.*@ \([0-9]*\)\..*/\1/p')"
[ -z "$DISP_PX" ] && DISP_PX="?"
[ -z "$DISP_HZ" ] && DISP_HZ="?"

# --- 7. Disk, OS & Uptime ---
OS_VER="$(sw_vers -productVersion 2>/dev/null || echo 'macOS')"
XNU_VER="$(uname -r 2>/dev/null || echo 'XNU')"
DISK_USED="-"; DISK_TOT="-"; DISK_PCT="0%"
read -r DISK_USED DISK_TOT DISK_PCT <<< "$(df -h / 2>/dev/null | awk 'NR==2{print $3, $2, $5}')"
DISK_USED="${DISK_USED:-"-"}"; DISK_TOT="${DISK_TOT:-"-"}"; DISK_PCT="${DISK_PCT:-0%}"
BOOT_S="$(sysctl -n kern.boottime 2>/dev/null | awk '{for(i=1;i<=NF;i++) if($i=="sec") {v=$(i+2); gsub(/[^0-9]/,"",v); print v; exit}}')"
UP_M=$(( (NOW_S - ${BOOT_S:-$NOW_S}) / 60 ))
if [ "$UP_M" -ge 60 ]; then
  UPTIME_STR="$((UP_M/60)) 小时 $((UP_M%60)) 分钟"
else
  UPTIME_STR="${UP_M} 分钟"
fi

# --- Format Numbers ---
SYS_W="$(awk -v m="$SYS_MW" 'BEGIN{printf "%.1f", m/1000.0}')"
IN_W="$(awk -v m="$IN_MW" 'BEGIN{printf "%.1f", m/1000.0}')"
BAT_W="$(awk -v m="$BAT_MW" 'BEGIN{printf "%.1f", m/1000.0}')"
VOLT_V="$(awk -v m="$VOLT_MV" 'BEGIN{printf "%.2f", m/1000.0}')"
AMP_A="$(awk -v m="$AMP_MA" 'BEGIN{printf "%.2f", m/1000.0}')"
BTEMP_C="$(awk -v t="$BTEMP_C100" 'BEGIN{printf "%.1f", t/100.0}')"
CPU_T_DECI=$(( C1_T > C0_T ? C1_T : C0_T ))
CPU_T="$(awk -v t="$CPU_T_DECI" 'BEGIN{printf "%.0f", t/10.0}')"
GPU_TC="$(awk -v t="$GPU_T" 'BEGIN{printf "%.0f", t/10.0}')"
SKIN_C="$(awk -v t="$SKIN_MC" 'BEGIN{printf "%.1f", t/1000.0}')"
C1_GHZ="$(awk -v m="$C1_MHZ" 'BEGIN{printf "%.2f", m/1000.0}')"
C0_GHZ="$(awk -v m="$C0_MHZ" 'BEGIN{printf "%.2f", m/1000.0}')"

if [ "$EXT" = "Yes" ]; then
  PWR_ICON="🔌"
  PWR_LABEL="电源供电 · ${CAP}% · 整机 ${SYS_W} W (输入 ${IN_W} W)"
else
  PWR_ICON="⚡"
  PWR_LABEL="电池供电 · ${CAP}% · 整机 ${SYS_W} W"
fi
if [ "$TTE" -gt 0 ] && [ "$TTE" -lt 6000 ] && [ "$EXT" != "Yes" ]; then
  TTE_STR="约 $((TTE/60)) 小时 $((TTE%60)) 分钟"
else
  TTE_STR="$([ "$EXT" = "Yes" ] && echo "外接供电中" || echo "估算中")"
fi
TSTATE_CN="正常"
[ "$TSTATE" != "nominal" ] && TSTATE_CN="温控限频 (${TSTATE})"

# ==================== MENU BAR TITLE ====================
echo "${PWR_ICON} ${SYS_W}W · ${CPU_T}°C · ${MEM_PCT}% | size=12 font=SFMono-Medium"

# ==================== DROPDOWN PANEL ====================
echo "---"
echo "Lenovo Legion Y700 五代 | sfimage=ipad.landscape color=#0A84FF"
echo "macOS ${OS_VER} · SM8850P + Adreno 840v2 | size=11 color=#8E8E93"
echo "---"
echo "处理器  ${CPU_PCT}% · 2P ${C1_GHZ} / 6E ${C0_GHZ} GHz · ${CPU_T}°C | sfimage=cpu"
echo "负载 ${LOAD_AVG} · 限幅 ${CPU_LIM}% (${TSTATE_CN}) | size=11 color=#8E8E93"
echo "当前温控: ${PROF_NAME} [${MANUAL_TAG}] | size=11 color=#8E8E93"
# Note: keep submenu parent titles static so SwiftBar v2.1.x incremental diff does not grey out submenus
echo "切换温控模式 | sfimage=flame color=#0A84FF"
echo "--🤖 恢复自动温控与刷新率联动 | shell=/usr/bin/sudo param1=-n param2=/usr/local/sbin/baldur-status-ctl param3=profile param4=auto terminal=false refresh=true"
echo "--🚀 手动：性能模式 (Performance) | shell=/usr/bin/sudo param1=-n param2=/usr/local/sbin/baldur-status-ctl param3=profile param4=1 terminal=false refresh=true"
echo "--⚖️ 手动：均衡模式 (Balanced) | shell=/usr/bin/sudo param1=-n param2=/usr/local/sbin/baldur-status-ctl param3=profile param4=0 terminal=false refresh=true"
echo "--🍃 手动：静音模式 (Quiet) | shell=/usr/bin/sudo param1=-n param2=/usr/local/sbin/baldur-status-ctl param3=profile param4=2 terminal=false refresh=true"
echo "---"
echo "内存  ${MEM_USED_GB} / ${MEM_TOT_GB} GB (${MEM_PCT}%) | sfimage=memorychip"
echo "活跃 ${MEM_ACT_GB} GB · 固定 ${MEM_WIRED_GB} GB · 压缩 ${MEM_COMP_GB} GB · 交换 ${SWAP_USED:-0M} | size=11 color=#8E8E93"
echo "---"
echo "实时网速  ↓ ${DOWN_STR}   ↑ ${NET_UP_STR} | sfimage=wifi"
echo "Wi-Fi (en0) · ${EN0_IP} | size=11 color=#8E8E93"
echo "---"
echo "${PWR_LABEL} | sfimage=bolt.batteryblock"
echo "电芯采样 ${VOLT_V} V · ${AMP_A} A · 电芯 ${BAT_W} W | size=11 color=#8E8E93"
echo "电池 ${BTEMP_C}°C · 机身 ${SKIN_C}°C · ${TTE_STR} | size=11 color=#8E8E93"
echo "---"
echo "图形显示  Adreno 840v2 · ${GPU_MHZ} MHz · 占用 ${GPU_BUSY}% · ${GPU_TC}°C | sfimage=display"
echo "屏幕/存储  ${DISP_PX}@${DISP_HZ}Hz · ${DISK_USED}/${DISK_TOT} (${DISK_PCT}) | size=11 color=#8E8E93"
echo "已运行时长  ${UPTIME_STR} · XNU ${XNU_VER} | size=11 color=#8E8E93"
echo "切换内置屏刷新率 | sfimage=sparkles color=#0A84FF"
echo "--165 Hz | shell=/usr/local/bin/baldur-hz-click.sh param1=165 terminal=false refresh=true"
echo "--120 Hz (推荐) | shell=/usr/local/bin/baldur-hz-click.sh param1=120 terminal=false refresh=true"
echo "--90 Hz | shell=/usr/local/bin/baldur-hz-click.sh param1=90 terminal=false refresh=true"
echo "--60 Hz (极限省电) | shell=/usr/local/bin/baldur-hz-click.sh param1=60 terminal=false refresh=true"
echo "--🤖 恢复自动刷新率联动 | shell=/usr/local/bin/baldur-hz-click.sh param1=auto terminal=false refresh=true"
echo "---"
echo "立即刷新 | sfimage=arrow.clockwise refresh=true"
echo "重启到安卓 (Slot A) | sfimage=arrow.triangle.2.circlepath color=#FF453A shell=/usr/bin/sudo param1=-n param2=/usr/local/sbin/baldur-status-ctl param3=reboot terminal=false"
