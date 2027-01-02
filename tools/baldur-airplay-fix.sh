#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Workaround for black screen when extending/mirroring a MacBook display to Y700 5th Gen (macOS).
#
# Root cause:
#   1) macOS-to-macOS AirPlay defaults to AVConference UDP mirroring (APEndpointStreamScreenUDP),
#      where the sender unconditionally encodes HEVC_Main444_AutoLevel (4:4:4), ignoring receiverSupports444=0.
#   2) Sm8750VideoVTHost / Iris VPU only accepts HEVC profiles 1/2/3 (4:2:0) and AVC 8-bit 4:2:0,
#      so VTVideoDecoderStartSession fails with -12910 (kVTVideoDecoderUnsupportedDataFormatErr) and
#      decodedFrameCount stays 0 (black screen).
#   3) Disabling AVConfBasedMirroringReceiverAllowAllDevices on the tablet hides it from macOS 27.0.1
#      System Settings -> Displays (-6723 kCanceledErr on /info when hasUDPMirroringSupport is absent).
#
# Fix:
#   - On Y700 (receiver): run `sudo ./baldur-airplay-fix.sh receiver`
#   - On MacBook (sender): run `sudo ./baldur-airplay-fix.sh sender` (then reboot if SIP blocks kickstart)
set -eu

PLIST=/Library/Preferences/com.apple.airplay

usage() {
    cat <<'EOF'
Usage:
  sudo baldur-airplay-fix.sh receiver       # Apply on Y700 (sets receiverSupports444=false, keeps UDP visible)
  sudo baldur-airplay-fix.sh sender         # Apply on MacBook (forces classic TCP APEndpointStreamScreen + 4:2:0)
  baldur-airplay-fix.sh status [target_ip]  # Show current prefs and optional receiver /info summary
  sudo baldur-airplay-fix.sh uninstall      # Remove keys written by this script
EOF
}

need_root() {
    if [ "$(id -u)" -ne 0 ]; then
        echo "error: please run with sudo" >&2
        exit 1
    fi
}

cmd="${1:-status}"
case "$cmd" in
    receiver)
        need_root
        # Ensure we do NOT hide hasUDPMirroringSupport from macOS 27.0.1 senders
        /usr/bin/defaults delete "$PLIST" AVConfBasedMirroringReceiverAllowAllDevices 2>/dev/null || true
        /usr/bin/defaults write "$PLIST" receiverSupports444 -bool false
        /usr/bin/killall cfprefsd 2>/dev/null || true
        # ControlCenter owns TCP :7000 (AirPlay Receiver)
        if [ -n "${SUDO_USER:-}" ]; then
            /usr/bin/su - "$SUDO_USER" -c 'killall ControlCenter 2>/dev/null || true'
        else
            /usr/bin/killall ControlCenter 2>/dev/null || true
        fi
        echo "receiver prefs applied:"
        /usr/bin/defaults read "$PLIST"
        echo "note: ControlCenter restarted to reload AirPlay Receiver (:7000)."
        ;;
    sender)
        need_root
        /usr/bin/defaults write "$PLIST" AVConfBasedMirroringSenderAllowAllDevices -bool false
        /usr/bin/defaults write "$PLIST" AVConferenceBasedScreenMirroring -int 0
        /usr/bin/defaults write "$PLIST" senderSupports4k60444 -int 0
        /usr/bin/killall cfprefsd 2>/dev/null || true
        echo "sender prefs applied:"
        /usr/bin/defaults read "$PLIST"
        if /bin/launchctl kickstart -k system/com.apple.AirPlayXPCHelper 2>/dev/null; then
            echo "AirPlayXPCHelper restarted."
        else
            echo "note: SIP blocked AirPlayXPCHelper kickstart; reboot the MacBook to apply."
        fi
        ;;
    status)
        echo "=== $PLIST ==="
        /usr/bin/defaults read "$PLIST" 2>&1 || true
        if [ -n "${2:-}" ]; then
            echo "=== http://${2}:7000/info ==="
            /usr/bin/curl --noproxy '*' -sS -m 5 -H "User-Agent: AirPlay/980.77.5" "http://${2}:7000/info" | \
                /usr/bin/python3 -c "import sys,plistlib; b=sys.stdin.buffer.read(); d=plistlib.loads(b) if b else {}; print({k:d.get(k) for k in ('name','model','osBuildVersion','hasUDPMirroringSupport','receiverHDRCapability','features')})"
        fi
        ;;
    uninstall)
        need_root
        for k in \
            receiverSupports444 \
            AVConfBasedMirroringReceiverAllowAllDevices \
            AVConfBasedMirroringSenderAllowAllDevices \
            AVConferenceBasedScreenMirroring \
            senderSupports4k60444; do
            /usr/bin/defaults delete "$PLIST" "$k" 2>/dev/null || true
        done
        /usr/bin/killall cfprefsd 2>/dev/null || true
        echo "removed AirPlay override keys from $PLIST."
        echo "note: reboot MacBook (or restart ControlCenter on Y700) to reload."
        ;;
    -h|--help|help)
        usage
        ;;
    *)
        usage >&2
        exit 1
        ;;
esac
