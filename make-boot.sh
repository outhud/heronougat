#!/bin/bash
# make-boot.sh KERNEL_BUILD_DIR : stage 6 boot image (from stage5/make-boot.sh; ramdisk files from stage6/ramdisk) for `fastboot boot` (RAM only):
#   ramdisk = the hero_headless 7.1 root (out/target/product/generic_armv6/root) with
#     /gbguard (ROM 1's guard, copied from htc-hero userland/gbguard; PID 1 via rdinit=/gbguard), which
#     execs /init.gb -> init (the 7.1 init, unchanged at /init), /sbin/busybox (static), init.hero.rc, fstab.hero,
#     /sbin/hero-mount, and /system/bin/sh -> /sbin/busybox (adb shell before /system is mounted)
#   kernel  = KERNEL_BUILD_DIR (zImage + hero.dtb, htc-hero tools/lts/build.sh output)
# Output: aosp/out/hero-stage6/boot/{ramdisk.cpio.gz,boot.img,cmdline.txt}
# env: LIFE (gbguard.life seconds, default 1800), EXTRA (more cmdline), PROPS (extra default.prop lines),
#      DEVSYS (default " hero.devsys=1": system.img loop attached read-write for tools/dev-sync.sh, D93; DEVSYS="" off),
#      HRT=1 (leave "highres=off" off the cmdline: for a kernel with CONFIG_HIGH_RES_TIMERS, kernel/hrt.fragment, D92),
#      EBI1_MIN_KHZ (memory bus minimum, default 160000; 0 leaves HBOOT's rate)
#      SD DMA: on by default with kernels from htc-hero 366f35c (port-lts 0021; D80/D81);
#        EXTRA=armmmci.msm7x00_dma=0 boots the same kernel with the old PIO path
#      NOPERF (baseline: without the stage 6 drawing defaults)
#      OC (D96, default 691200 since 2026-12-01 at the owner's request; OC= turns it off): allow the CPU up to that
#        overclock row (kernel 0005: hero_acpu.oc_khz on the cmdline, ro.hero.oc_max for init.hero.rc, which sets
#        oc_allow and scaling_max_freq at boot; ondemand still scales 176000..OC). 576000/614400/652800/691200 passed
#        60 s stress each (s13-oc3); long-term use is being proved by use. A kernel without 0005 ignores both.
#      GPU_HWC=1: RAM-only GPU HAL overlay + private blob (no system image replacement)
#      HWC (stage 13h, HWC.md; default 1 since 2026-12-01 at the owner's request; HWC=0 turns it off, the A/B and
#        escape hatch): the zero-copy GPU composer. default.prop selects gralloc.herohw3d + hwcomposer.herohwc and
#        SurfaceFlinger's RGB565 client target with three buffers (frameworks/native 0007, 0008); the cmdline gives
#        msm_hw3d its gralloc pool (kernel 0006-0008: HWC_POOL_KB of EBI, default 6144, + HWC_SMI_KB of SMI, default
#        4096; make-images.sh
#        patches the GPU library's reserves to the same sizes). HWC=0 = gralloc.herodrm, no composer, no pool.
#        Off with NOPERF and GPU_HWC=1.
#      RELEASE=1 (RELEASE.md): the flashable boot image for the 2.5 MB boot partition: no gbguard (TESTGUARD=1 adds
#        it back, for unattended RAM test boots of the release layout), no dev mode, no crumb watchdog; adbd, healthd
#        and busybox from /system (ramdisk symlinks; make-images.sh copies them), no keymap payload, xz (ARM BCJ)
#        ramdisk, hero.dir=heroart, ro.hero.reboot_normal=1 (init.hero.rc sets the kernel's hero_reboot_normal: a plain
#        restart boots the system, htc-hero cdd58c7; the cmdline is at boot.img v0's 512-byte limit); fails if
#        boot.img is larger than the partition (2621440 B).
#      HERO_DIR (RELEASE=1 test images): the SD directory instead of heroart, e.g. a candidate beside the installed one
#      HERO_MOUNT: the hero-mount binary (tools/hero-mount/build.sh), required
set -eu
RELEASE=${RELEASE:-0}; TESTGUARD=${TESTGUARD:-0}; GUARD=1; [ "$RELEASE" = 1 ] && [ "$TESTGUARD" != 1 ] && GUARD=0
[ "$RELEASE" = 1 ] && DEVSYS=
HERO_MOUNT=${HERO_MOUNT:?set HERO_MOUNT (tools/hero-mount/build.sh)}
OC=${OC-691200}
HWC=${HWC-1}; { [ -n "${NOPERF:-}" ] || [ "${GPU_HWC:-0}" = 1 ]; } && HWC=0
HERE=$(cd "$(dirname "$0")" && pwd); AOSP=$(readlink -f "${AOSP:?set AOSP to the android-7.1.2_r39 tree}"); KB=${1:?kernel build dir}
P=$AOSP/out/target/product/generic_armv6; O=$AOSP/out/hero-stage6/boot; R=$O/root
rm -rf "$O"; mkdir -p "$O"; cp -a "$P/root" "$R"
# The guard is PID 1 via rdinit=/gbguard and execs /init.gb, a symlink to the real 7.1 /init. First-stage
# init runs restorecon("/init") (file_contexts: init_exec) and re-execs argv[0]; the exec of the
# init_exec file is what moves init from the kernel to the init SELinux domain (s5-boot2: with init
# renamed to a rootfs-labelled /init.gb, init stayed in u:r:kernel:s0 and refused every service
# without an explicit seclabel, servicemanager included).
ln -s init "$R/init.gb"
[ "$GUARD" = 1 ] && { cp "${GBGUARD:?GBGUARD: a gbguard binary (development boots only)}" "$R/gbguard"; chmod 750 "$R/gbguard"; }
# hero-mount (RELEASE.md K3; replaces hero-mount.sh + loopdio): the SD card, system.img and userdata.img on loop0/1
cp "$HERO_MOUNT" "$R/sbin/hero-mount"; chmod 755 "$R/sbin/hero-mount"
cp "$HERE/ramdisk/init.hero.rc" "$HERE/ramdisk/fstab.hero" "$R/"
cp "$HERE/ramdisk/hero-splash.sh" "$HERE/ramdisk/hero-input.sh" "$HERE/ramdisk/hero-zram.sh" "$HERE/ramdisk/hero-sensors.sh" "$HERE/ramdisk/hero-gps.sh" "$HERE/ramdisk/ueventd.hero.rc" "$R/"
# BOOTSAMPLE=1 (development): the boot-time sampler (init.hero.rc starts it when ro.hero.bootsample=1)
[ "${BOOTSAMPLE:-0}" = 1 ] && cp "$HERE/ramdisk/hero-bootsample.sh" "$R/"
# PRELOAD=<file> (development): zygote preloads this class list (init.hero.rc bind-mounts it over the system one)
[ -n "${PRELOAD:-}" ] && cp "$PRELOAD" "$R/hero-preloaded-classes"
if [ "$RELEASE" = 1 ]; then
  # from /system once it is mounted (make-images.sh puts them there); the scripts above run after that
  for b in adbd healthd; do rm -f "$R/sbin/$b"; ln -s /system/bin/$b "$R/sbin/$b"; done
  ln -s /system/xbin/busybox "$R/sbin/busybox"
else
  cp "${BUSYBOX:?set BUSYBOX (tools/busybox/build.sh)}" "$R/sbin/busybox"; chmod 755 "$R/sbin/busybox"
  bash "$HERE/prepare-input.sh" "$R/hero-input"
  mkdir -p "$R/system/bin"; ln -sf /sbin/busybox "$R/system/bin/sh"
fi
# default.prop additions (no system image rebuild needed):
# - ro.media.maxmem: mediaextractor/mediacodec cap their address space (RLIMIT_AS) at 20 % of RAM unless
#   this is set; 20 % of 193 MB is ~38 MB, too small to map ICU + libraries + the binder buffer (s5-boot4/5:
#   "unable to mmap transaction memory", a crash loop that rotated zygote's tombstone away).
# - dalvik.vm.checkjni=false: eng builds turn CheckJNI on, which slows zygote's start a lot on this CPU.
# - ro.logd.size: keep enough log to see a crash.
# - ro.sf.lcd_density=160 (stage 6): the panel is 320x480 at 3.2" (180 dpi); mdpi as on the stock ROM.
#   SurfaceFlinger complained that it was undefined (s5-boot14).
# - dalvik.vm.dex2oat-filter=interpret-only (stage 6): a dex file run without an odex (s5-boot14: uiautomator)
#   made the runtime start dex2oat with "speed", minutes of CPU that starved the boot.
# - ro.hero.fbblank=1 (stage 6, frameworks/native): screen off blanks the panel (FBIOBLANK) when there is
#   no hardware composer; before, the last frame stayed lit (s6-b2).
# - ro.hero.rgb565=1 (stage 6, D64): opaque windows get RGB_565 buffers: +40 % HeroBench frame rate.
# - ro.hero.drawtex=1 + ro.hardware.gralloc=herodrm (stage 6, D67/D68): 1:1 layers composited as a memcpy,
#   frames page-flipped through KMS: +30 % more (s6-b15 vs s6-b16).
# - ro.hero.anr_scale=4 (stage 8, D87; frameworks/base): service and broadcast ANR timeouts x4 (80 s for a
#   foreground service start, 40 s for a foreground broadcast): SystemUI's start during boot overran 20 s and
#   was killed as a "bg anr" up to 3 times (s8-b1-ui).
# - persist.sys.strictmode.disable=true (stage 8b, D88): eng builds flash a red border for every StrictMode
#   violation (disk access on a UI thread), which on this SD-card system is all the time (owner, s8-owner-1).
# - ro.product.model / ro.product.manufacturer (D88): Settings > About showed the product's internal name
#   "Hero headless (ARMv6)"; default.prop is read before build.prop, so these win (ro.* are set once).
# - wifi.interface=wlan0 (stage 9, D89): libhardware_legacy names the supplicant socket after it and falls back
#   to "sta" (s9-w1: "Unable to open connection to supplicant on @android:wpa_sta").
# - ro.telephony.default_network=0 (stage 11, D91): GSM/WCDMA preferred. rild's library and port (/dev/smd0, the
#   kernel's smd_tty, enabled with smd_tty.enable=1 below) are in the board's system.prop (build.prop): rild.* are
#   not read-only, so build.prop, read after default.prop, would win anyway. hero.ril.autostart=1 starts rild
#   (init.hero.rc); PROPS="hero.ril.autostart=0" holds it until the hook sets it to 1.
# - ro.config.ringtone/notification_sound/alarm_alert (stage 12, D92): defaults from AudioPackage13 (the media scanner
#   sets them on a /data without them). The cmdline enables the sound card (msm7k_audio.enable=1) and the 3.5 mm jack
#   switch (leds_hero_microp.jack=1).
cat >> "$R/default.prop" <<'PROP'
ro.media.maxmem=268435456
dalvik.vm.checkjni=false
ro.logd.size=1048576
debug.sf.nobootanimation=1
ro.sf.lcd_density=160
dalvik.vm.dex2oat-filter=interpret-only
ro.hero.fbblank=1
ro.hero.rgb565=1
ro.hero.drawtex=1
ro.hardware.gralloc=herodrm
ro.hero.anr_scale=4
persist.sys.strictmode.disable=true
ro.product.model=HTC Hero
ro.product.manufacturer=HTC
wifi.interface=wlan0
ro.telephony.default_network=0
hero.ril.autostart=1
ro.config.ringtone=Titania.ogg
ro.config.notification_sound=Tethys.ogg
ro.config.alarm_alert=Osmium.ogg
ro.hero.audioservices=1
# D92 s12-b1: OMX.google codecs in the player's own process (one ringtone: 5.4 s played per 10 s, against
# 0.3 s with the codec in mediacodec, whose binder thread took 65 % of the CPU)
media.stagefright.codecremote=false
# D95 (stage 13b): Android's small-device mode (no recents thumbnails, smaller caches, apps' isLowRamDevice paths)
# and at most 2 background processes (init.hero.rc at boot_completed; was unlimited: 15 resident, ~95 of 128 MB
# zram in use, page-fault stalls on every tap, s13-p3)
ro.config.low_ram=true
ro.hero.bg_procs=2
# Stage 15 (CAMERA.md): start cameraserver for the camera.hero HAL (init.hero.rc)
ro.hero.camera=1
PROP
# RELEASE: the release name in Settings > About (build number); default.prop is read before build.prop and the first
# value of a ro.* property wins. HERO_VERSION comes from release/make-release.sh.
[ "$RELEASE" = 1 ] && printf '%s\n' "ro.build.display.id=${HERO_VERSION:-HeroNougat dev}" "ro.hero.version=${HERO_VERSION:-HeroNougat dev}" "ro.hero.reboot_normal=1" >> "$R/default.prop"
# NOPERF=1: leave out the stage 6 drawing defaults (rgb565, drawtex, KMS gralloc) for a baseline boot;
# read-only properties cannot be overridden by later lines (the first value wins)
[ -n "${NOPERF:-}" ] && sed -i -e '/^ro.hero.rgb565=1$/d' -e '/^ro.hero.drawtex=1$/d' -e '/^ro.hardware.gralloc=herodrm$/d' "$R/default.prop"
[ -n "${OC:-}" ] && echo "ro.hero.oc_max=$OC" >> "$R/default.prop"
[ "${BOOTSAMPLE:-0}" = 1 ] && echo "ro.hero.bootsample=1" >> "$R/default.prop"
[ -n "${PRELOAD:-}" ] && echo "ro.hero.preload_override=1" >> "$R/default.prop"
# HWC=1 (stage 13h, HWC.md section 9): the GPU composer (gralloc.herohw3d replaces gralloc.herodrm: the same KMS
# framebuffer HAL plus the msm_hw3d pool), before PROPS so that an A/B boot can still override these keys
if [ "$HWC" = 1 ]; then
  sed -i 's/^ro.hardware.gralloc=herodrm$/ro.hardware.gralloc=herohw3d/' "$R/default.prop"
  printf '%s\n' '# Stage 13h (HWC.md): the zero-copy GPU composer and its RGB565 client target' \
    ro.hardware.hwcomposer=herohwc ro.hero.hwc_fb565=1 ro.hero.hwc_fb_buffers=3 >> "$R/default.prop"
fi
# PROPS: extra default.prop lines for an A/B boot (e.g. PROPS="ro.hero.rgb565=1")
# (a key already in default.prop is replaced: init keeps the first value of a ro.* property, so an appended
# duplicate would be ignored)
for p in ${PROPS:-}; do awk -v k="${p%%=*}" 'index($0, k "=") != 1' "$R/default.prop" > "$R/default.prop.new"
  mv "$R/default.prop.new" "$R/default.prop"; echo "$p" >> "$R/default.prop"; done
# Optional HWC experiment: every process sees the matching gralloc ABI from boot.
# Keep the QCOM library outside EGL's automatic driver search, so screenshots,
# unsupported layers, and apps retain the software renderer.
if [ "${GPU_HWC:-0}" = 1 ]; then
  [ -z "${NOPERF:-}" ] || { echo "GPU_HWC requires the herodrm defaults" >&2; exit 1; }
  G="$R/hero-gpu"; mkdir -p "$G/hw"
  cp -a "$P/system/lib/hw/." "$G/hw/"
  test -f "$G/hw/hwcomposer.herogpu.so"
  cp "$P/system/bin/herogpu-test" "$P/system/bin/herogpu-surface-test" "$G/"
  python3 "$HERE/vendor/hero/hwcomposer-herogpu/prepare-blob.py" \
    "${GPU_BLOB:-$AOSP/out/hero-stage6/blobs/libGLES_qcom.so}" "$G/libGLES_qcom.so"
  chmod 755 "$G/herogpu-test" "$G/herogpu-surface-test"
  cat >> "$R/default.prop" <<'GPU_PROP'
ro.hardware.hwcomposer=herogpu
ro.hero.gpu=1
ro.hero.gpu.library=/hero-gpu/libGLES_qcom.so
GPU_PROP
  if [ "${GPU_VALIDATE:-0}" = 1 ]; then
    cat > "$G/validate.sh" <<'GPU_TEST'
#!/sbin/busybox sh
/sbin/busybox timeout 90 /hero-gpu/herogpu-test /system/lib/egl/libGLES_hero.so 64 64 > /dev/herogpu-software.txt 2>&1
/sbin/busybox timeout 90 /hero-gpu/herogpu-test /hero-gpu/libGLES_qcom.so 320 480 > /dev/herogpu-hardware.txt 2>&1
GPU_TEST
    cat >> "$R/init.hero.rc" <<'GPU_VALIDATE_RC'

on post-fs
    exec u:r:su:s0 root root -- /sbin/busybox sh /hero-gpu/validate.sh
GPU_VALIDATE_RC
  fi
  cat >> "$R/init.hero.rc" <<'GPU_RC'

# RAM-only HWC/gralloc overlay, installed before graphics services start.
on post-fs
    exec u:r:su:s0 root root -- /sbin/busybox mount -o bind /hero-gpu/hw /system/lib/hw
GPU_RC
fi
# cpio (newc, all root:root) with Python: no host mkbootfs dependency
python3 - "$R" "$O/ramdisk.cpio" <<'PY'
import os, sys, stat
root, out = sys.argv[1], sys.argv[2]
ents = []
for d, ds, fs in os.walk(root):
    ds.sort(); fs.sort()
    for n in ds + fs:
        ents.append(os.path.relpath(os.path.join(d, n), root))
ents.sort()
with open(out, 'wb') as f:
    ino = 300000
    def rec(name, mode, data, nlink=1):
        global ino; ino += 1
        nb = name.encode() + b'\0'
        hdr = '070701' + ''.join('%08x' % v for v in (ino, mode, 0, 0, nlink, 0, len(data), 0, 0, 0, 0, len(nb), 0))
        f.write(hdr.encode() + nb); f.write(b'\0' * ((4 - (110 + len(nb)) % 4) % 4))
        f.write(data); f.write(b'\0' * ((4 - len(data) % 4) % 4))
    for e in ents:
        p = os.path.join(root, e); st = os.lstat(p)
        if stat.S_ISLNK(st.st_mode): rec(e, 0o120777, os.readlink(p).encode())
        # no group/other write bits: 7.1 init skips "insecure" (group/world-writable) rc files (s5-boot1)
        elif stat.S_ISDIR(st.st_mode): rec(e, 0o040000 | (st.st_mode & 0o7755), b'', 2)
        else: rec(e, 0o100000 | (st.st_mode & 0o7755), open(p, 'rb').read())
    rec('TRAILER!!!', 0, b'')
PY
if [ "$RELEASE" = 1 ]; then xz --check=crc32 --arm --lzma2=preset=9e -c "$O/ramdisk.cpio" > "$O/ramdisk.cpio.gz"; rm "$O/ramdisk.cpio"
else gzip -9n "$O/ramdisk.cpio"; fi	# (the release ramdisk is xz under the same name: pack.py takes it as is)
# firmware_class.path (stage 9, D89): the kernel loads ti-connectivity/wl1251-fw.bin from the system image
# (make-images.sh copies it there; Android has no /lib/firmware). leds_hero_microp.light=1 (stage 10, D90): the
# microP light sensor (opt-in in htc-hero's driver) for the sensors HAL.
CMD="$([ "$GUARD" = 1 ] && printf 'rdinit=/gbguard ')printk.devkmsg=on no_console_suspend=1 panic=1 nohz=off$([ -n "${HRT:-}" ] || printf ' highres=off')$([ "$RELEASE" = 1 ] || printf ' hero_crumb.wdog=20') hero_battery.smem_cable=1 androidboot.hardware=hero androidboot.selinux=permissive$([ "$GUARD" = 1 ] && printf ' gbguard.life=%s' "${LIFE:-1800}")$([ "$RELEASE" = 1 ] && printf ' hero.dir=%s' "${HERO_DIR:-heroart}") hero_clk.ebi1_min_khz=${EBI1_MIN_KHZ:-160000} firmware_class.path=/system/etc/firmware leds_hero_microp.light=1 smd_tty.enable=1 msm7k_audio.enable=1 leds_hero_microp.jack=1${DEVSYS-" hero.devsys=1"}${OC:+ hero_acpu.oc_khz=$OC}$([ "$HWC" != 1 ] || printf ' msm_hw3d.pool_kb=%s msm_hw3d.pool_smi_kb=%s androidboot.hero.hwc_pool_kb=%s androidboot.hero.hwc_smi_kb=%s' "${HWC_POOL_KB:-6144}" "${HWC_SMI_KB:-4096}" "${HWC_POOL_KB:-6144}" "${HWC_SMI_KB:-4096}")${EXTRA:+ $EXTRA}"
echo "$CMD" > "$O/cmdline.txt"
# RELEASE: no DTB rng-seed (pack.py would give every user the same credited seed); hero-mount credits the phone's
# own <dir>/random-seed instead (made by the installer, renewed every boot)
rm -f "$O/boot.img"
HERO_RNG_SEED=$([ "$RELEASE" = 1 ] && echo 0 || echo 1) python3 -I "$HERE/tools/pack.py" "$KB" "$O/ramdisk.cpio.gz" "$O/boot.img" "$CMD" | tail -2
[ -s "$O/boot.img" ] || { echo "pack.py made no boot.img" >&2; exit 1; }
ls -l "$O/ramdisk.cpio.gz" "$O/boot.img"; sha256sum "$O/boot.img"
if [ "$RELEASE" = 1 ]; then n=$(stat -c%s "$O/boot.img")
  [ "$n" -le 2621440 ] || { echo "RELEASE: boot.img is $n B, more than the 2621440-B boot partition" >&2; exit 1; }
  echo "RELEASE: boot.img $n B, $((2621440 - n)) B free in the boot partition$([ "$GUARD" = 1 ] && printf ' (TESTGUARD: with gbguard)')"; fi
