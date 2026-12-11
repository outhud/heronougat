#!/bin/bash
# make-images.sh : /sdcard/hero-s5/{system.img,userdata.img} for stage 6 (raw ext4 for loop devices); from
# stage5/make-images.sh, plus the PC-compiled odex files (ODEX, default aosp/out/hero-stage6/odex, made by
# dexpreopt.sh) and stage6/system-overlay (input device files):
#   system.img   = out/target/product/generic_armv6/system + the host-built boot image in
#                  system/framework/arm (BOOT, default aosp/out/hero-stage5/bootimg), sized to fit + 15 %
#   userdata.img = empty, USERDATA_MB (default 256)
# SELinux labels from the build's file_contexts. Output: aosp/out/hero-stage5/sd/
# RELEASE=1 (RELEASE.md): no HTC vendor files staged (the installer copies the user's own to the SD card and
#   /system/bin/hero-vendor converts and bind-mounts them at boot): empty placeholders at their paths instead;
#   USERDATA_MB defaults to 1024. KMOD=<kernel m4build/<id> dir>: its loadable modules into /system/lib/modules
#   and /system/etc/init/hero-modules.rc, which loads them in dependency order at post-fs (release kernels).
set -eu
if [ "${RELEASE:-0}" = 1 ]; then WL1251_FW=; ACOUSTIC=; OEMCAMERA=; HWC_GLES=; OMXVIDEO=; USERDATA_MB=${USERDATA_MB:-1024}; fi
HERE=$(cd "$(dirname "$0")" && pwd); AOSP=$(readlink -f "${AOSP:?set AOSP to the android-7.1.2_r39 tree}")
P=$AOSP/out/target/product/generic_armv6; O=$(readlink -m "${OUTDIR:-$AOSP/out/hero-stage6/sd}"); S=$O/system	# OUTDIR: under aosp/ (docker)
BOOT=$(readlink -f "${BOOT:-$AOSP/out/hero-stage5/bootimg}")
[ -f "$P/system/priv-app/Provision/Provision.apk" ] || {
  echo 'Missing AOSP Provision: build the Provision target before making a fresh system image.' >&2
  exit 1
}
rm -rf "$S"; mkdir -p "$O"; cp -a "$P/system" "$S"	# only the staging tree: STAGE_ONLY keeps the images
mkdir -p "$S/framework/arm"; cp "$BOOT"/arm/boot*.art "$BOOT"/arm/boot*.oat "$S/framework/arm/"
# EGL: the 7.1 loader skips "libGLES_android.so" outside the emulator; the same software renderer under
# another name is found by its libGLES_*.so search (hero_headless.mk).
[ -f "$S/lib/egl/libGLES_android.so" ] && cp "$S/lib/egl/libGLES_android.so" "$S/lib/egl/libGLES_hero.so"
ODEX=$(readlink -f "${ODEX:-$AOSP/out/hero-stage6/odex}")
[ -d "$ODEX/system" ] && (cd "$ODEX/system" && find . -name '*.odex' | while read -r f; do mkdir -p "$S/$(dirname "$f")"; cp "$f" "$S/$f"; done)
echo "odex files: $(find "$S" -name '*.odex' | wc -l)"
cp -r "$HERE/system-overlay/." "$S/"
# Wi-Fi firmware (stage 9, D89): the TI wl1251 firmware from the stock ROM, kept outside git in htc-hero
# (m10/firmware); the kernel loads it from here (firmware_class.path=/system/etc/firmware, make-boot.sh).
# WL1251_FW="" builds an image without it.
FW=${WL1251_FW-}
if [ -n "$FW" ]; then mkdir -p "$S/etc/firmware/ti-connectivity"; cp "$FW" "$S/etc/firmware/ti-connectivity/wl1251-fw.bin"; echo "wl1251 firmware: $(stat -c%s "$FW") B"; fi
# Stage 12 (D92): HTC's acoustic table (from the stock ROM, never committed; htc-hero A1): without it the mic gives
# only DC. init.hero.rc loads it into the modem at boot (msm7k_audio.acoustic_reload). ACOUSTIC="" leaves it out.
AC=${ACOUSTIC-}
if [ -n "$AC" ]; then mkdir -p "$S/etc/firmware"; cp "$AC" "$S/etc/firmware/msm7k_acoustic.bin"; echo "acoustic table: $(stat -c%s "$AC") B"; fi
# Stage 15 (camera, CAMERA.md): HTC's liboemcamera.so from the stock ROM (never committed), un-prelinked so the 7.1
# linker can load it anywhere (stage6/tools/unprelink.py); camera.hero dlopens /system/lib/liboemcamera.so.
# OEMCAMERA="" leaves it out.
OC=${OEMCAMERA-}
if [ -n "$OC" ] && [ -f "$OC" ]; then python3 -I "$HERE/tools/unprelink.py" "$OC" "$S/lib/liboemcamera.so" | tail -1; fi
# Stage 13h (GPU composer, HWC.md section 9): the composer's GPU library = the stock ERE27 libGLES_qcom.so from the
# owner's phone (never committed) with hero-art's private one-instruction patches (stage6/hal/hwc-hero/patch-blob.py:
# SurfaceFlinger's UID, RGB565 direct textures, and gralloc reserves that match make-boot.sh's msm_hw3d pool,
# HWC_POOL_KB/HWC_SMI_KB), in /system/lib/herohwc: outside EGL's driver search, so apps keep the software renderer.
# HWC_GLES="" leaves it out (the composer then runs without the GPU: direct flips and CPU conversion only).
HG=${HWC_GLES-}
if [ -n "$HG" ] && [ -f "$HG" ]; then mkdir -p "$S/lib/herohwc"
  python3 -I "$HERE/vendor/hero/hwc-hero/patch-blob.py" "$HG" "$S/lib/herohwc/libGLES_qcom.so" uid direct565 \
    reserve=$(printf '%#x' $(( ${HWC_POOL_KB:-6144} * 1024 ))) smireserve=$(printf '%#x' $(( ${HWC_SMI_KB:-4096} * 1024 ))) | tail -1
  chmod 644 "$S/lib/herohwc/libGLES_qcom.so"; fi
# 1.0-beta5 (VIDEO-DEC.md, VIDEO-ENC.md): HTC's OMX video components and their ADSP glue from the stock ROM (never
# committed), loaded by libstagefrighthw (vendor/hero omx-hero): libOmxCore, libmm-adspsvc, libOmxH264Dec, libOmxVidEnc
# as they are, libOmxMpeg4Dec with its text relocations allowed (tools/textrel-fix.py; hero-vendor does the same on a
# release phone). OMXVIDEO="" leaves them out (Google's software MPEG-4/H.263 decoder remains).
OV=${OMXVIDEO-}
if [ -n "$OV" ] && [ -f "$OV/libOmxCore.so" ]; then
  for f in libOmxCore.so libmm-adspsvc.so libOmxH264Dec.so libOmxVidEnc.so; do cp "$OV/$f" "$S/lib/$f"; done
  python3 -I "$HERE/tools/textrel-fix.py" "$OV/libOmxMpeg4Dec.so" "$S/lib/libOmxMpeg4Dec.so" | tail -1
  chmod 644 "$S"/lib/libOmx*.so "$S/lib/libmm-adspsvc.so"; echo "OMX video components: 5"; fi
# Release ramdisk (make-boot.sh RELEASE=1, RELEASE.md K3): /sbin/{adbd,healthd,busybox} are symlinks to these copies
cp "$P/root/sbin/adbd" "$P/root/sbin/healthd" "$S/bin/"; chmod 755 "$S/bin/adbd" "$S/bin/healthd"
mkdir -p "$S/xbin"; cp "${BUSYBOX:?set BUSYBOX (tools/busybox/build.sh)}" "$S/xbin/busybox"; chmod 755 "$S/xbin/busybox"
# HeroNougat's boot logo (ramdisk hero-splash.sh shows it at post-fs-data)
python3 -I "$HERE/release/splash.py" "$S/etc/hero-splash.rgb565"
# Release (RELEASE.md): the list of stock vendor files hero-vendor accepts, and empty placeholders for its bind mounts
cp "$HERE/release/known-vendor.sha256" "$S/etc/hero-vendor.sha256"
if [ "${RELEASE:-0}" = 1 ]; then
  for f in etc/firmware/ti-connectivity/wl1251-fw.bin etc/firmware/msm7k_acoustic.bin lib/liboemcamera.so lib/herohwc/libGLES_qcom.so \
           lib/libOmxCore.so lib/libmm-adspsvc.so lib/libOmxH264Dec.so lib/libOmxMpeg4Dec.so lib/libOmxVidEnc.so; do
    mkdir -p "$S/$(dirname "$f")"; : > "$S/$f"; chmod 644 "$S/$f"; done
  echo "release: vendor placeholders"
  # Development tools (vendor/hero/dev-packages.txt, HERO_DEV=true builds): removing them from the product does not
  # remove what an earlier build installed into out/, so their installed files (module-info.json) are deleted here.
  python3 -I - "$AOSP" "$S" <<'PY'
import json, os, shutil, sys
aosp, S = sys.argv[1:]
info = json.load(open(os.path.join(aosp, 'out/target/product/generic_armv6/module-info.json')))
pre = 'out/target/product/generic_armv6/system/'; n = 0
for m in open(os.path.join(aosp, 'vendor/hero/dev-packages.txt')).read().split():
    for p in info.get(m, {}).get('installed', []):
        if not p.startswith(pre): continue
        rel = p[len(pre):]; parts = rel.split('/')
        t = os.path.join(S, *parts[:2]) if parts[0] in ('app', 'priv-app') else os.path.join(S, rel)
        if os.path.isdir(t): shutil.rmtree(t); n += 1
        elif os.path.lexists(t): os.remove(t); n += 1
        if os.path.lexists(t): sys.exit('release: %s still there' % t)
print('release: %d development tool paths removed' % n)
PY
fi
if [ -n "${KMOD:-}" ]; then
  mkdir -p "$S/lib/modules"; cp "$KMOD"/modules/*.ko "$S/lib/modules/"; chmod 644 "$S"/lib/modules/*.ko
  python3 -I "$HERE/release/modules-rc.py" "$KMOD" > "$S/etc/init/hero-modules.rc"
  echo "modules: $(ls "$S/lib/modules" | wc -l) ($(grep -c insmod "$S/etc/init/hero-modules.rc") insmod lines)"
fi
bash "$HERE/prepare-input.sh" "$S"
# Boot time (stage 6, D49): services this product does not need while booting start only at
# sys.boot_completed (ramdisk init.hero.rc); at boot they loaded their libraries from the SD card alongside
# zygote. bootanim is dropped: with debug.sf.nobootanimation=1 it draws nothing, yet it took 62 s to load
# its libraries and exit (s6-b7). DEFER="" keeps stock behaviour.
for rc in ${DEFER-cameraserver drmserver mediadrmserver mediacodec mediaextractor mediaserver perfprofd}; do
  f="$S/etc/init/$rc.rc"; [ -f "$f" ] && sed -i '0,/^service /{/^service /a\    disabled
}' "$f" && echo "deferred: $(grep -m1 '^service' "$f" | cut -d' ' -f2)"; done
[ -n "${DEFER-x}" ] && rm -f "$S/etc/init/bootanim.rc" && echo "bootanim.rc removed"
# STAGE_ONLY=1 (D93): stop here; the staged tree is what tools/dev-sync.sh pushes into a dev-mode phone.
python3 -I "$HERE/tools/manifest.py" "$S" > "$O/system.stage.manifest"
[ "${STAGE_ONLY:-0}" = 1 ] && { echo "staged only: $S ($(wc -l < "$O/system.stage.manifest") entries)"; exit 0; }
kb=$(du -sk "$S" | cut -f1); mb=$(( kb * 115 / 100 / 1024 + 16 ))
# Release: a read-only system needs no room to grow; every byte of the image is written to the SD card at install
# (s16-bench: ~0.46 s per MB in CWM). 4 % + 12 MB covers the ext4 metadata.
[ "${RELEASE:-0}" = 1 ] && mb=$(( kb * 104 / 100 / 1024 + 12 ))
rel() { echo "/aosp/${1#$AOSP/}"; }
"$HERE/docker/run.sh" "out/host/linux-x86/bin/make_ext4fs -l ${mb}M -a system -S $(rel "$P/root/file_contexts.bin") $(rel "$O/system.img") $(rel "$S") >/dev/null &&
  out/host/linux-x86/bin/make_ext4fs -l ${USERDATA_MB:-256}M -a data -S $(rel "$P/root/file_contexts.bin") $(rel "$O/userdata.img") >/dev/null"
cp "$O/system.stage.manifest" "$O/system.img.manifest"	# what system.img holds (run-s6.sh push -> phone manifest)
ls -l "$O"/*.img; echo "system: ${kb} KB of files in a ${mb} MB image"
