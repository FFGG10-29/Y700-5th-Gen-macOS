#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Uninstaller for baldur-faceid and sudo_local PAM entry.
set -euo pipefail

if [[ "$(id -u)" -ne 0 ]]; then
  echo "请使用 sudo 运行: sudo $0 [--purge-data]"
  exit 1
fi

PURGE_DATA=0
for arg in "$@"; do
  case "$arg" in
    --purge-data) PURGE_DATA=1 ;;
  esac
done

launchctl bootout system/local.baldur.faceid 2>/dev/null || true
rm -f /Library/LaunchDaemons/local.baldur.faceid.plist /var/run/baldur-faceid.sock

if [[ -f /etc/pam.d/sudo_local ]]; then
  sed -i '' '/pam_baldur_faceid\.so/d' /etc/pam.d/sudo_local
fi

rm -f /usr/local/bin/baldur-faceid /usr/local/lib/pam/pam_baldur_faceid.so

if [[ "$PURGE_DATA" -eq 1 ]]; then
  rm -rf "/Library/Application Support/BaldurFaceID" /etc/baldur_faceid.conf
  echo "baldur-faceid 已彻底卸载并清除全部人脸模板与配置。"
else
  echo "baldur-faceid 已卸载（保留了 /Library/Application Support/BaldurFaceID 与 /etc/baldur_faceid.conf；加 --purge-data 可一并清除）。"
fi
