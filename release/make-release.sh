#!/bin/bash
# make-release.sh KERNEL_BUILD_DIR : the flashable HeroNougat zip (RELEASE.md) on the Intenso drive.
#   1. boot.img: make-boot.sh RELEASE=1 through tools/boot-variant.sh (QEMU layout proof; the size gate in
#      make-boot.sh refuses more than the 2,621,440-B boot partition)
#   2. system.img + an empty userdata.img (USERDATA_MB, default 1024): make-images.sh RELEASE=1 KMOD=<kernel>
#      (no HTC vendor files, placeholders, the kernel's modules) into aosp/out/hero-release/sd
#   3. the zip: META-INF/com/google/android/update-binary (release/installer), boot.img, heroart/system.img,
#      heroart/userdata.img, known-vendor.sha256, VERSION, SHA256SUMS; signed with the AOSP test key (whole-file,
#      signapk -w) unless SIGN=0. TEST=1 adds heroart/TEST_NO_BOOT_WRITE: the installer then never writes the boot
#      partition (RAM test sessions, RELEASE.md T2).
# env: OUT (default out/), NOIMAGES=1 reuses aosp/out/hero-release/sd,
#      BOOTIMG=<file> uses that boot.img (each make-boot build differs in pack.py's random DTB rng-seed).
# The kernel's System.map and vmlinux are kept next to the zip (oopses: the release kernel has no KALLSYMS).
set -eu
HA=$(cd "$(dirname "$0")/.." && pwd); AOSP=$(readlink -f "${AOSP:?set AOSP to the android-7.1.2_r39 tree}"); K=$(readlink -f "${1:?kernel build dir (m4build/<id>)}")
OUT=${OUT:-$HA/out}; SD=$AOSP/out/hero-release/sd; mkdir -p "$OUT"
# HeroNougat (owner 2026-12-02): HeroNougat-<RELVER>-<YYYYMMDD>[-test].zip; RELVER 1.0-beta1, 1.0-beta2, ... 1.0
RELVER=${RELVER:-1.0-beta1}; DATE=$(date +%Y%m%d)
GIT="$(git -C "$HA" rev-parse --short HEAD)$(git -C "$HA" diff --quiet HEAD || echo +)"
export HERO_VERSION="HeroNougat $RELVER ($DATE)"
NAME=HeroNougat-$RELVER-$DATE$([ "${TEST:-0}" = 1 ] && echo -test || true)
echo "== $NAME (kernel $(basename "$K"))"
if [ -n "${BOOTIMG:-}" ]; then B=$(readlink -f "$BOOTIMG"); echo "boot.img: $B (given; $(stat -c%s "$B") B)"	# e.g. the image a test boot used
  [ "$(stat -c%s "$B")" -le 2621440 ] || { echo "boot.img larger than the boot partition"; exit 1; }
else O6=$AOSP/out/hero-stage6; RELEASE=1 "$HA/make-boot.sh" "$K" > "$O6/mkboot-release.log" 2>&1 || { tail -5 "$O6/mkboot-release.log"; exit 1; }
  rm -rf "$O6/boot-release"; cp -a "$O6/boot" "$O6/boot-release"
  B=$AOSP/out/hero-stage6/boot-release/boot.img; grep 'RELEASE:' "$AOSP/out/hero-stage6/mkboot-release.log"; fi
if [ "${NOIMAGES:-0}" != 1 ]; then
  env RELEASE=1 KMOD="$K" OUTDIR="$SD" "$HA/make-images.sh" > "$OUT/make-images-$NAME.log" 2>&1 ||
    { tail -20 "$OUT/make-images-$NAME.log"; exit 1; }
  tail -3 "$OUT/make-images-$NAME.log"
fi
T=$AOSP/out/hero-release/zip; rm -rf "$T"; mkdir -p "$T"
python3 -I - "$T/unsigned.zip" "$B" "$SD/system.img" "$SD/userdata.img" "$HA/release/installer/update-binary" \
  "$HA/release/known-vendor.sha256" "$HERO_VERSION
heronougat $GIT, kernel $(basename "$K")" "${TEST:-0}" <<'PY'
import hashlib, sys, zipfile
out, boot, system, data, ub, kv, ver, test = sys.argv[1:]
def sha(p):
    h = hashlib.sha256()
    with open(p, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''): h.update(b)
    return h.hexdigest()
files = [('boot.img', boot), ('heroart/system.img', system), ('heroart/userdata.img', data)]
extra = {'VERSION': (ver + '\n').encode()}
if test == '1': extra['heroart/TEST_NO_BOOT_WRITE'] = b''
sums = ''.join('%s  %s\n' % (sha(p), n) for n, p in files)
sums += ''.join('%s  %s\n' % (hashlib.sha256(v).hexdigest(), n) for n, v in extra.items())
with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    zi = zipfile.ZipInfo('META-INF/com/google/android/update-binary', (2026, 1, 1, 0, 0, 0))
    zi.external_attr = 0o755 << 16; zi.compress_type = zipfile.ZIP_DEFLATED
    z.writestr(zi, open(ub, 'rb').read())
    z.writestr('META-INF/com/google/android/updater-script', '# hero-art ROM 2: the installer is update-binary (a shell script)\n')
    for n, p in files: z.write(p, n)
    for n, v in extra.items(): z.writestr(n, v)
    z.write(kv, 'known-vendor.sha256'); z.writestr('SHA256SUMS', sums)
print('zip: %s' % out)
PY
if [ "${SIGN:-0}" = 1 ]; then	# off by default: signapk writes data descriptors, which the recovery busybox 1.16 unzip refuses (s16-t1)
  "$HA/docker/run.sh" "java -Djava.library.path=out/host/linux-x86/lib64 -jar out/host/linux-x86/framework/signapk.jar -w build/target/product/security/testkey.x509.pem build/target/product/security/testkey.pk8 /aosp/${T#$AOSP/}/unsigned.zip /aosp/${T#$AOSP/}/signed.zip" &&
    mv "$T/signed.zip" "$OUT/$NAME.zip" || { echo "signing failed"; exit 1; }
else mv "$T/unsigned.zip" "$OUT/$NAME.zip"; fi
rm -rf "$T"; cp "$K/System.map" "$OUT/$NAME.System.map"; cp "$K/vmlinux" "$OUT/$NAME.vmlinux"
( cd "$OUT" && sha256sum "$NAME.zip" > "$NAME.zip.sha256" )
ls -l "$OUT/$NAME.zip"; cat "$OUT/$NAME.zip.sha256"
