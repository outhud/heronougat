#!/bin/bash
# build-boot-image.sh OUTDIR [dex2oat options...] : the ARMv6 boot image, built on the host by the
# aosp_armv6 host dex2oat(d) in the build container: OUTDIR/arm/boot.{art,oat} for
# --instruction-set=arm --instruction-set-variant=arm1136jf-s (the board's
# DEX2OAT_TARGET_CPU_VARIANT is "generic", so the variant is passed explicitly), from the boot jars
# core-oj core-libart okhttp bouncycastle apache-xml (conscrypt is left out, as in stage 1), with
# dex locations /system/framework/<jar>.jar. FILTER (default speed) is the compiler filter, BASE
# (default 0x70000000) the image base. OUTDIR must be under aosp/. The runtime uses it with
# -Ximage:<OUTDIR as seen by the runtime>/boot.art.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd); AOSP=$(readlink -f "${AOSP:?set AOSP to the android-7.1.2_r39 tree}")
OUT=$(readlink -m "$1"); shift
case $OUT in $AOSP/*) ;; *) echo "OUTDIR must be under aosp/" >&2; exit 2 ;; esac
OUT=/aosp/${OUT#$AOSP/}
JARS=${JARS:-"core-oj core-libart okhttp bouncycastle apache-xml"}  # stage 5: the full BOOTCLASSPATH
ARGS=
for m in $JARS; do
  ARGS="$ARGS --dex-file=/aosp/out/target/common/obj/JAVA_LIBRARIES/${m}_intermediates/javalib.jar"
  ARGS="$ARGS --dex-location=/system/framework/$m.jar"
done
DEX2OAT=${DEX2OAT:-dex2oatd}
exec "$HERE/docker/run.sh" "mkdir -p $OUT/arm && rm -f $OUT/arm/boot.art $OUT/arm/boot.oat && \
  ANDROID_ROOT=/nonexistent ANDROID_DATA=/tmp ART_ARMV6_SOFT_FLOAT_LOWERING=${ART_ARMV6_SOFT_FLOAT_LOWERING:-} ART_ARMV6_INTRINSICS_OFF=${ART_ARMV6_INTRINSICS_OFF:-} out/host/linux-x86/bin/$DEX2OAT \
  ${XARGS:-} $ARGS \
  --oat-file=$OUT/arm/boot.oat --image=$OUT/arm/boot.art --base=${BASE:-0x70000000} \
  --instruction-set=arm --instruction-set-variant=${VARIANT:-arm1136jf-s} \
  --compiler-filter=${FILTER:-speed} $*"
