#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# User-space refresh rate click wrapper for BaldurStatus (SwiftBar).
set -eu

if [ "$#" -lt 1 ] || [ -z "${1:-}" ]; then
  echo "Usage: $0 <60|90|120|165|auto>" >&2
  exit 2
fi

if [ "$1" = "auto" ]; then
  /usr/bin/sudo -n /usr/local/sbin/baldur-status-ctl hz auto
  /bin/launchctl kickstart -k "gui/$(id -u)/local.baldur.hz-auto" >/dev/null 2>&1 || true
  rm -f /tmp/baldur_status_hz.cache
else
  /usr/bin/sudo -n /usr/local/sbin/baldur-status-ctl hz "$1"
  if ! /usr/local/bin/baldur-set-hz "$1"; then
    /usr/bin/osascript -e 'display notification "刷新率切换失败，请检查当前显示模式" with title "BaldurStatus"' || true
    exit 1
  fi
  rm -f /tmp/baldur_status_hz.cache
fi
