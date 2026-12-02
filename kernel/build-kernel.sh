#!/bin/bash
# build-kernel.sh KSRC OUT : the HeroNougat kernel from a heronougat-kernel checkout (Linux 7.3.5 + the HTC Hero port)
# with arch/arm/configs/heronougat_defconfig. OUT gets zImage, hero.dtb, Image, System.map, vmlinux, modules/ (flat,
# stripped) and modroot/ (modules_install, for modules.dep): the layout make-boot.sh and make-images.sh (KMOD=) take.
# Needs an arm-linux-gnueabi- cross compiler.
set -eu
KSRC=$(readlink -f "${1:?usage: build-kernel.sh KSRC OUT}"); OUT=$(readlink -m "${2:?OUT}"); mkdir -p "$OUT"
MK=(make -s -C "$KSRC" O="$OUT/build" ARCH=arm CROSS_COMPILE=${CROSS_COMPILE:-arm-linux-gnueabi-})
# the crash-breadcrumb driver (CONFIG_HERO_CRUMB) records which build ran: its header is generated, not in git
echo "#define HERO_CRUMB_BUILD \"heronougat-$(git -C "$KSRC" describe --always --dirty 2>/dev/null || echo src)\"" \
  > "$KSRC/arch/arm/mach-msm7x00/hero_crumb_build.h"
"${MK[@]}" heronougat_defconfig
"${MK[@]}" -j"$(nproc)" zImage dtbs modules
rm -rf "$OUT/modroot" "$OUT/modules"; "${MK[@]}" INSTALL_MOD_PATH="$OUT/modroot" INSTALL_MOD_STRIP=1 modules_install
mkdir -p "$OUT/modules"; find "$OUT/modroot" -name '*.ko' -exec cp {} "$OUT/modules/" \;
B=$OUT/build; cp "$B/arch/arm/boot/zImage" "$B/arch/arm/boot/Image" "$B/System.map" "$B/vmlinux" "$OUT/"
cp "$B/arch/arm/boot/dts/qcom/msm7200a-hero.dtb" "$OUT/hero.dtb"
echo "zImage $(stat -c%s "$OUT/zImage") B, $(ls "$OUT/modules" | wc -l) modules in $OUT"
