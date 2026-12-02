#!/sbin/busybox sh
# Supply validated key maps before InputReader starts, including on older SD system images.
# Everything changed here is in /dev tmpfs; /system stays read-only.
set -eu
B=/sbin/busybox
SRC=${HERO_INPUT_SOURCE:-/hero-input/usr}
DST=/dev/hero-input/usr
[ ! -f /dev/hero-input.ready ] || exit 0
# The release ramdisk has no payload: its fresh system image carries the key maps (RELEASE.md).
[ -d "$SRC" ] || exit 0
[ -f "$SRC/keylayout/keypad.kl" ]
[ -f "$SRC/keychars/Generic.kcm" ]
$B mkdir -p "$DST"
for entry in /system/usr/*; do
  name=${entry##*/}
  case "$name" in
    keylayout|keychars|idc)
      $B mkdir -p "$DST/$name"
      $B cp -a "$entry/." "$DST/$name/"
      ;;
    *)
      # Retain ICU and other large immutable data without copying it into RAM.
      if [ -d "$entry" ]; then
        $B mkdir -p "$DST/$name"
        $B mount -o bind "$entry" "$DST/$name"
      else
        $B cp -a "$entry" "$DST/"
      fi
      ;;
  esac
done
$B cp -a "$SRC/." "$DST/"
# Include the ICU/share submounts: a nonrecursive bind would hide their contents.
$B mount -o rbind "$DST" /system/usr
$B touch /dev/hero-input.ready
echo 'hero-input: validated Android 7 key maps installed in RAM' > /dev/kmsg
