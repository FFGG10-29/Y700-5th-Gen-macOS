#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Launch QQ (or another Electron/Chromium app via --app) with ANGLE SwiftShader
# software rasterization flags to avoid NMAdrenoMetal Skia/partial-raster glitches
# without modifying the app bundle or breaking its code signature.
set -eu

QQ_APP="${BALDUR_QQ_APP:-/Applications/QQ.app}"

while [ $# -gt 0 ]; do
    case "$1" in
        --app)
            [ $# -ge 2 ] || { echo "baldur-qq: --app requires a path" >&2; exit 2; }
            QQ_APP="$2"
            shift 2
            ;;
        --help|-h)
            cat <<'EOF'
Usage: baldur-qq [--app /Applications/QQ.app] [-- extra args...]

Launches QQ (or another Electron/Chromium macOS app) with software ANGLE
(SwiftShader) flags so UI text, tiles, and chat bubbles render cleanly on
NMAdrenoMetal without modifying the signed application bundle.
EOF
            exit 0
            ;;
        --)
            shift
            break
            ;;
        *)
            break
            ;;
    esac
done

if [ ! -d "$QQ_APP" ]; then
    echo "baldur-qq: app not found: $QQ_APP" >&2
    exit 1
fi

APP_EXEC_PREFIX="$QQ_APP/Contents/MacOS/"
APP_NAME=$(/usr/bin/basename "$QQ_APP" .app)

# If the app is already running, check whether it was launched with SwiftShader.
RUNNING_ARGS=$(/bin/ps -Aww -o args= 2>/dev/null | /usr/bin/grep -F "$APP_EXEC_PREFIX" | /usr/bin/grep -v "Helper" || true)
if [ -n "$RUNNING_ARGS" ]; then
    case "$RUNNING_ARGS" in
        *"--use-angle=swiftshader"*)
            exec /usr/bin/open "$QQ_APP"
            ;;
        *)
            # Gracefully quit the non-compat instance so macOS passes our --args on relaunch.
            /usr/bin/osascript -e "tell application \"$APP_NAME\" to quit" >/dev/null 2>&1 || true
            _i=0
            while [ "$_i" -lt 25 ]; do
                if ! /bin/ps -Aww -o args= 2>/dev/null | /usr/bin/grep -Fq "$APP_EXEC_PREFIX"; then
                    break
                fi
                /bin/sleep 0.2
                _i=$((_i + 1))
            done
            ;;
    esac
fi

exec /usr/bin/open "$QQ_APP" --args \
    --use-gl=angle \
    --use-angle=swiftshader \
    --disable-gpu-rasterization \
    --disable-accelerated-2d-canvas \
    --disable-accelerated-video-encode \
    --disable-accelerated-video-decode \
    --disable-partial-raster \
    --disable-checker-imaging \
    --disable-zero-copy \
    "$@"
