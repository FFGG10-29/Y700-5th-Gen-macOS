#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# On-demand SenseVoice int8 offline speech model manager for Baldur OSK (TouchKeys engine).
# Downloads and SHA-256 verifies the pinned sherpa-onnx SenseVoice model (~228 MB extracted)
# and ensures user-level macOS 27.3 TCC microphone permission for baldur-osk.
set -euo pipefail

MODEL_NAME="sherpa-onnx-sense-voice-zh-en-ja-ko-yue-int8-2024-07-17"
MODEL_URL="${BALDUR_VOICE_MODEL_URL:-https://github.com/k2-fsa/sherpa-onnx/releases/download/asr-models/${MODEL_NAME}.tar.bz2}"
MODEL_SHA256="7d1efa2138a65b0b488df37f8b89e3d91a60676e416f515b952358d83dfd347e"
OSK_BIN="/opt/baldur/libexec/baldur-osk"
OSK_BID="org.baldur.osk"

if [ "$(id -u)" -eq 0 ]; then
  DEFAULT_DIR="/Library/Application Support/org.baldur.osk/voice"
else
  DEFAULT_DIR="$HOME/Library/Application Support/org.baldur.osk/voice"
fi
DEST_DIR="${BALDUR_VOICE_MODEL_DIR:-$DEFAULT_DIR}"

usage() {
  cat <<'EOF'
Usage: baldur-voice-model <install|status|uninstall|grant-mic>

Manage the SenseVoice int8 offline speech model (~228 MB) and microphone TCC
authorization for TouchKeys in baldur-osk.
Once installed, reopen the keyboard (or long-press 中/英 -> 语音输入) to enable offline dictation.

Commands:
  install    Download, SHA-256 verify, install model, and ensure microphone TCC permission
  status     Show installed model path and size
  uninstall  Remove the installed model files
  grant-mic  Pre-grant user-level kTCCServiceMicrophone for baldur-osk (macOS 27.3 ProtectedSystem)

Environment overrides:
  BALDUR_VOICE_MODEL_DIR  Override install directory
  BALDUR_VOICE_MODEL_URL  Override tarball download URL (mirror)
EOF
}

find_installed_dir() {
  local d
  for d in \
    "$DEST_DIR" \
    "$HOME/Library/Application Support/org.baldur.osk/voice" \
    "/Library/Application Support/org.baldur.osk/voice" \
    "/Applications/TouchKeys.app/Contents/Resources"; do
    if [ -r "$d/model.int8.onnx" ] && [ -r "$d/tokens.txt" ]; then
      printf '%s\n' "$d"
      return 0
    fi
  done
  return 1
}

collect_user_tcc_dbs() {
  local db
  shopt -s nullglob
  for db in \
    "/private/var/containers/Data/ProtectedSystem"/*/Data/Library/Application\ Support/com.apple.TCC/TCC.db \
    "/Users"/*/Library/Application\ Support/com.apple.TCC/TCC.db; do
    if [ -f "$db" ] && [ ! -L "$db" ]; then
      printf '%s\n' "$db"
    fi
  done
  shopt -u nullglob
}

grant_mic_tcc_root() {
  if ! command -v sqlite3 >/dev/null 2>&1; then
    echo "WARN: sqlite3 not found; skipping TCC microphone pre-grant." >&2
    return 1
  fi

  local db owner changed=0 found=0 cur
  while IFS= read -r db; do
    [ -n "$db" ] || continue
    found=1
    owner=""
    if command -v stat >/dev/null 2>&1; then
      owner="$(stat -f '%u:%g' "$db" 2>/dev/null || true)"
    fi

    local db_changed=0
    cur="$(sqlite3 "$db" "SELECT auth_value FROM access WHERE service='kTCCServiceMicrophone' AND client='${OSK_BIN}' AND client_type=1;" 2>/dev/null || echo "")"
    if [ "$cur" != "2" ]; then
      sqlite3 "$db" "INSERT OR REPLACE INTO access (service, client, client_type, auth_value, auth_reason, auth_version, csreq, flags) VALUES ('kTCCServiceMicrophone', '${OSK_BIN}', 1, 2, 4, 1, NULL, 0);" 2>/dev/null && db_changed=1
    fi

    cur="$(sqlite3 "$db" "SELECT auth_value FROM access WHERE service='kTCCServiceMicrophone' AND client='${OSK_BID}' AND client_type=0;" 2>/dev/null || echo "")"
    if [ "$cur" != "2" ]; then
      sqlite3 "$db" "INSERT OR REPLACE INTO access (service, client, client_type, auth_value, auth_reason, auth_version, csreq, flags) VALUES ('kTCCServiceMicrophone', '${OSK_BID}', 0, 2, 4, 1, NULL, 0);" 2>/dev/null && db_changed=1
    fi

    if [ "$db_changed" -eq 1 ]; then
      if [ -n "$owner" ]; then
        chown "$owner" "$db" "${db}-wal" "${db}-shm" "${db}-journal" 2>/dev/null || true
      fi
      changed=1
      echo "TCC: granted kTCCServiceMicrophone in $db"
    fi
  done < <(collect_user_tcc_dbs)

  if [ "$found" -eq 0 ]; then
    echo "WARN: no user-level TCC.db found yet (will be retried on next boot)." >&2
    return 1
  fi

  if [ "$changed" -eq 1 ]; then
    killall tccd 2>/dev/null || true
    echo "TCC: reloaded tccd for microphone permission."
  else
    echo "TCC: kTCCServiceMicrophone already granted for baldur-osk."
  fi
  return 0
}

cmd_grant_mic() {
  if [ "$(id -u)" -eq 0 ]; then
    grant_mic_tcc_root
    return $?
  fi

  # Non-root path: delegate to com.baldur.power-helper (uid=0) if available.
  if [ -f /System/Library/LaunchDaemons/com.baldur.power-helper.plist ] && [ ! -L /tmp/baldur-power-req ]; then
    printf 'grant-mic-tcc\n' > /tmp/baldur-power-req
    local i=0
    while [ "$i" -lt 15 ] && [ -f /tmp/baldur-power-req ]; do
      sleep 0.2
      i=$((i + 1))
    done
    if [ ! -f /tmp/baldur-power-req ]; then
      echo "TCC: requested microphone permission grant via com.baldur.power-helper."
      return 0
    fi
  fi

  echo "NOTE: run with sudo to pre-grant microphone TCC directly:"
  echo "  sudo /opt/baldur/bin/baldur-voice-model grant-mic"
  return 0
}

cmd_status() {
  local found
  if found="$(find_installed_dir)"; then
    echo "INSTALLED: $found"
    ls -lh "$found/model.int8.onnx" "$found/tokens.txt"
    return 0
  fi
  echo "NOT INSTALLED (target: $DEST_DIR)"
  return 1
}

cmd_install() {
  local tmpdir archive
  tmpdir="$(mktemp -d "${TMPDIR:-/tmp}/baldur-voice.XXXXXX")"
  trap 'rm -rf "${tmpdir:-}"' EXIT
  archive="$tmpdir/${MODEL_NAME}.tar.bz2"

  echo "Downloading SenseVoice int8 model (~155 MB compressed)..."
  echo "  URL: $MODEL_URL"
  curl -fL --retry 3 --retry-delay 3 -o "$archive" "$MODEL_URL"

  echo "Verifying SHA-256..."
  if command -v shasum >/dev/null 2>&1; then
    printf '%s  %s\n' "$MODEL_SHA256" "$archive" | shasum -a 256 -c -
  else
    printf '%s  %s\n' "$MODEL_SHA256" "$archive" | sha256sum -c -
  fi

  echo "Extracting model.int8.onnx and tokens.txt..."
  tar -xjf "$archive" -C "$tmpdir" "${MODEL_NAME}/model.int8.onnx" "${MODEL_NAME}/tokens.txt"

  mkdir -p "$DEST_DIR"
  mv -f "$tmpdir/${MODEL_NAME}/model.int8.onnx" "$DEST_DIR/model.int8.onnx.new"
  mv -f "$tmpdir/${MODEL_NAME}/tokens.txt" "$DEST_DIR/tokens.txt.new"
  chmod 0644 "$DEST_DIR/model.int8.onnx.new" "$DEST_DIR/tokens.txt.new"
  mv -f "$DEST_DIR/model.int8.onnx.new" "$DEST_DIR/model.int8.onnx"
  mv -f "$DEST_DIR/tokens.txt.new" "$DEST_DIR/tokens.txt"

  echo "Ensuring microphone TCC permission for baldur-osk..."
  cmd_grant_mic || true

  echo "DONE: SenseVoice offline model installed at $DEST_DIR"
  echo "Reopen the virtual keyboard to use offline voice input (按住说)."
}

cmd_uninstall() {
  rm -f "$DEST_DIR/model.int8.onnx" "$DEST_DIR/tokens.txt"
  rmdir "$DEST_DIR" 2>/dev/null || true
  echo "REMOVED: $DEST_DIR"
}

case "${1:-}" in
  install)   cmd_install ;;
  status)    cmd_status ;;
  uninstall) cmd_uninstall ;;
  grant-mic) cmd_grant_mic ;;
  -h|--help) usage ;;
  *)         usage >&2; exit 2 ;;
esac
