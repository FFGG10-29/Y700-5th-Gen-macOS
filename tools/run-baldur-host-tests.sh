#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run self-contained Baldur driver C++ host unit tests under ASan + UBSan + -Werror.
# Designed for both local macOS/Linux verification and GitHub Actions CI.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
XNU_KIT="$ROOT/xnu-kit"
CXX="${CXX:-c++}"
OUT="$(mktemp -d)"
export CXX OUT
trap 'rm -rf "$OUT"' EXIT

cd "$XNU_KIT"

PASS=0
run_test() {
  local name="$1"
  shift
  echo "=== [host-test] $name ==="
  "$@"
  PASS=$((PASS + 1))
}

# 1. GPU (SM8850 Adreno 840v2 OPPs, bus, ACD, TSENS5, DCVS/BW-DCVS, FNC1 ABI v2, GL surface)
run_test "baldur-gpu-sm8850" bash -c '
  "$CXX" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/gpu/BaldurGpu -Idrivers/soc/gpu \
    drivers/soc/gpu/tests/baldur-gpu-sm8850.cpp -o "$OUT/t_gpu"
  "$OUT/t_gpu"
'

# 2. Bluetooth (WCN7860 Broadcom VSCs, Extended LE translation, AirDrop BLE, A2DP/SCO)
run_test "bluetooth-hci-shim" bash -c '
  "$CXX" -std=c++17 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/bluetooth \
    drivers/soc/bluetooth/tests/hci_shim.cpp -o "$OUT/t_bt"
  "$OUT/t_bt"
'

# 3. Hardware backlight (AW99706A)
run_test "baldur-backlight" bash -c '
  "$CXX" -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/board/baldur/backlight \
    drivers/board/baldur/backlight/tests/backlight.cpp -o "$OUT/t_bl"
  "$OUT/t_bl"
'

# 4. UFS storage (root partition, sleep clocks, async queue, and optional AHIT encoder)
run_test "ufs-root-publication" bash -c '
  "$CXX" -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/ufs \
    drivers/soc/ufs/tests/root_publication.cpp -o "$OUT/t_ufs_pub"
  "$OUT/t_ufs_pub"
'
run_test "ufs-sleep-clocks" bash -c '
  "$CXX" -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/ufs \
    drivers/soc/ufs/tests/sleep_clocks.cpp -o "$OUT/t_ufs_clk"
  "$OUT/t_ufs_clk"
'
run_test "ufs-async-queue" bash -c '
  ! grep -q "NATIVE_UFS_POLL_ONLY=1" tools/build-support/drivers.py
  "$CXX" -std=c++17 -O1 -Wall -Wextra -Werror -pthread -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/ufs \
    drivers/soc/ufs/tests/async_queue.cpp -o "$OUT/t_ufs_aq"
  "$OUT/t_ufs_aq"
'
if [ -f drivers/soc/ufs/tests/root_power_ahit.cpp ]; then
  run_test "ufs-root-power-ahit" bash -c '
    "$CXX" -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Idrivers/soc/ufs \
      drivers/soc/ufs/tests/root_power_ahit.cpp -o "$OUT/t_ufs_ahit"
    "$OUT/t_ufs_ahit"
  '
fi

# 5. USB DWC3 gadget, CDC-NCM, QMP Combo PHY v8, and optional USB30 cold-boot guard
run_test "usb-acm-rx" bash -c '
  "$CXX" -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/usb/Sm8750Dwc3 \
    drivers/soc/usb/Sm8750Dwc3/tests/usb_gadget_host.cpp -o "$OUT/t_usb_gadget"
  "$OUT/t_usb_gadget"
'
run_test "qmp-usb3-phy" bash -c '
  "$CXX" -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/usb/Sm8750Dwc3 \
    drivers/soc/usb/Sm8750Dwc3/tests/qmp_usb3_phy_host.cpp -o "$OUT/t_qmp_usb3"
  "$OUT/t_qmp_usb3"
'
if [ -f drivers/soc/usb/host/Sm8750UsbHost/tests/baldur_usb30_cold_host.cpp ]; then
  run_test "usb-host-baldur-cold" bash -c '
    "$CXX" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Idrivers/soc/usb/host/Sm8750UsbHost -Idrivers/soc/usb/Sm8750Dwc3 \
      drivers/soc/usb/host/Sm8750UsbHost/tests/baldur_usb30_cold_host.cpp -o "$OUT/t_usb_cold"
    "$OUT/t_usb_cold"
  '
fi

# 6. SMMU stage-1 DRAM map & common log formatter
run_test "smmu-dram-stage1" bash -c '
  "$CXX" -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/common/smmu \
    drivers/common/smmu/tests/dram_stage1.cpp -o "$OUT/t_smmu"
  "$OUT/t_smmu"
'
run_test "common-log-line" bash -c '
  "$CXX" -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/common/log \
    drivers/common/log/tests/log_line.cpp -o "$OUT/t_log"
  "$OUT/t_log"
'

# 7. DisplayPort D0/D1/D2/D6 + PHY table generator
run_test "dp-d0" bash -c '
  python3 drivers/soc/dp/dp-phy-tables.py header drivers/soc/dp "$OUT/DpQmpTables.h"
  "$CXX" -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/dp -I"$OUT" \
    drivers/soc/dp/tests/dp_d0_host.cpp -o "$OUT/t_dp"
  "$OUT/t_dp"
'

# 8. microSD SDHC2 (CMD17/18 reads, CMD24/25 writes, PRG CMD13 polling, hot-unplug)
if [ -f drivers/soc/sdhc/tests/sdhc_host.cpp ]; then
  run_test "sdhc-host" bash -c '
    "$CXX" -std=c++17 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Idrivers/soc/sdhc \
      drivers/soc/sdhc/tests/sdhc_host.cpp -o "$OUT/t_sdhc"
    "$OUT/t_sdhc"
  '
fi

echo "ALL $PASS BALDUR HOST UNIT TESTS PASSED."
