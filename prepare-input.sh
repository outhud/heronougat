#!/usr/bin/env bash
# Assemble and validate the small Android 7 input-map payload for an image or RAM overlay.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
AOSP=$(readlink -f "${AOSP:?set AOSP to the android-7.1.2_r39 tree}")
DEST=${1:?destination root}
MAPS=$AOSP/frameworks/base/data/keyboards
VALIDATE=${VALIDATEKEYMAPS:-$AOSP/out/host/linux-x86/bin/validatekeymaps}
# WAKE was removed from Android's .kl flags. Validate before touching output.
"$VALIDATE" "$HERE/system-overlay/usr/keylayout/keypad.kl" \
  "$MAPS/Generic.kl" "$MAPS/Generic.kcm" "$MAPS/Virtual.kcm"
mkdir -p "$DEST/usr/keylayout" "$DEST/usr/keychars" "$DEST/usr/idc"
cp "$MAPS/Generic.kl" "$DEST/usr/keylayout/"
cp "$MAPS/Generic.kcm" "$MAPS/Virtual.kcm" "$DEST/usr/keychars/"
cp "$HERE/system-overlay/usr/keylayout/keypad.kl" "$DEST/usr/keylayout/"
cp "$HERE/system-overlay/usr/idc/"*.idc "$DEST/usr/idc/"
chmod 755 "$DEST/usr" "$DEST/usr/keylayout" "$DEST/usr/keychars" "$DEST/usr/idc"
chmod 644 "$DEST/usr/keylayout/"*.kl "$DEST/usr/keychars/"*.kcm "$DEST/usr/idc/"*.idc
