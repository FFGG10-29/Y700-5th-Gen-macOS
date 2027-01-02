#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# On-device build & installer for baldur-faceid (front-camera 2D face unlock + sudo_local PAM).
set -euo pipefail

if [[ "$(id -u)" -ne 0 ]]; then
  echo "请使用 sudo 运行: sudo $0 [--enable-sudo-pam]"
  exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SRC_DIR="$SCRIPT_DIR/src"
ENABLE_SUDO_PAM=0
for arg in "$@"; do
  case "$arg" in
    --enable-sudo-pam) ENABLE_SUDO_PAM=1 ;;
  esac
done

echo "[1/5] 编译 baldur-faceid 与 pam_baldur_faceid.so..."
mkdir -p /usr/local/bin /usr/local/lib/pam "/Library/Application Support/BaldurFaceID"
chmod 700 "/Library/Application Support/BaldurFaceID"

clang -fobjc-arc -O2 -Wall -Wextra -Werror \
  -I"$SRC_DIR" \
  "$SRC_DIR/baldur_face_capture.m" \
  "$SRC_DIR/baldur_face_embed.m" \
  "$SRC_DIR/baldur_faceid.m" \
  -framework Foundation \
  -framework CoreGraphics \
  -framework ImageIO \
  -framework IOKit \
  -framework Vision \
  -lm \
  -o /usr/local/bin/baldur-faceid
chmod 755 /usr/local/bin/baldur-faceid
codesign -f -s - /usr/local/bin/baldur-faceid 2>/dev/null || true

clang -O2 -Wall -Wextra -Werror -bundle \
  "$SRC_DIR/pam_baldur_faceid.c" \
  -lpam \
  -o /usr/local/lib/pam/pam_baldur_faceid.so
chmod 644 /usr/local/lib/pam/pam_baldur_faceid.so
codesign -f -s - /usr/local/lib/pam/pam_baldur_faceid.so 2>/dev/null || true

echo "[2/5] 写入默认配置文件 /etc/baldur_faceid.conf..."
if [[ ! -f /etc/baldur_faceid.conf ]]; then
  cat > /etc/baldur_faceid.conf <<'EOF'
# BaldurFaceID 配置（2D 前摄便捷解锁，非 SEP 硬件隔离）
THRESHOLD=0.78
TIMEOUT_MS=2500
WARMUP_FRAMES=2
ENROLL_SAMPLES=5
REQUIRE_FRAME_DIFF=0
LOCKSCREEN_ENABLE=1
EOF
  chmod 644 /etc/baldur_faceid.conf
fi

echo "[3/5] 部署锁屏刷脸后台守护进程 local.baldur.faceid..."
PLIST="/Library/LaunchDaemons/local.baldur.faceid.plist"
cat > "$PLIST" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key>
  <string>local.baldur.faceid</string>
  <key>ProgramArguments</key>
  <array>
    <string>/usr/local/bin/baldur-faceid</string>
    <string>daemon</string>
  </array>
  <key>RunAtLoad</key>
  <true/>
  <key>KeepAlive</key>
  <true/>
  <key>StandardOutPath</key>
  <string>/var/log/baldur-faceid.log</string>
  <key>StandardErrorPath</key>
  <string>/var/log/baldur-faceid.log</string>
</dict>
</plist>
EOF
chown root:wheel "$PLIST"
chmod 644 "$PLIST"
launchctl bootout system/local.baldur.faceid 2>/dev/null || true
launchctl bootstrap system "$PLIST"

echo "[4/5] 配置 sudo PAM (/etc/pam.d/sudo_local)..."
PAM_LINE="auth       sufficient     /usr/local/lib/pam/pam_baldur_faceid.so"
if [[ "$ENABLE_SUDO_PAM" -eq 1 ]]; then
  if [[ ! -f /etc/pam.d/sudo_local ]]; then
    if [[ -f /etc/pam.d/sudo_local.template ]]; then
      cp /etc/pam.d/sudo_local.template /etc/pam.d/sudo_local
    else
      echo "# sudo_local: local config file which survives system updates" > /etc/pam.d/sudo_local
    fi
  fi
  if ! grep -Fq "pam_baldur_faceid.so" /etc/pam.d/sudo_local; then
    echo "$PAM_LINE" >> /etc/pam.d/sudo_local
  fi
  chmod 644 /etc/pam.d/sudo_local
  echo "  已写入 /etc/pam.d/sudo_local（未录入或超时时自动回退密码）"
else
  echo "  未自动修改 /etc/pam.d/sudo_local；如需为 sudo 启用刷脸，可重跑加 --enable-sudo-pam"
fi

echo "[5/5] 完成！下一步请录入人脸："
echo "  sudo baldur-faceid enroll"
echo "  sudo baldur-faceid verify"
