#!/bin/bash
# build.sh KERNEL_TREE OUT : hero-mount (hero_mount.c) as a static ARMv6 binary of a few KB, with the kernel tree's
# header-only nolibc and its installed UAPI headers (no C library: the ramdisk has to stay small, RELEASE.md K3).
set -eu
K=${1:?kernel tree}; OUT=${2:?output file}; HERE=$(cd "$(dirname "$0")" && pwd)
H=$(mktemp -d); trap 'rm -rf "$H"' EXIT
make -s -C "$K" ARCH=arm headers_install INSTALL_HDR_PATH="$H" >/dev/null
arm-linux-gnueabi-gcc -Os -march=armv6 -marm -static -nostdlib -fno-stack-protector -fno-asynchronous-unwind-tables \
  -Wall -Wextra -Werror -include "$K/tools/include/nolibc/nolibc.h" -I "$K/tools/include/nolibc" -I "$H/include" \
  -o "$OUT" "$HERE/hero_mount.c" -lgcc
arm-linux-gnueabi-strip "$OUT"
ls -l "$OUT" | awk '{print "hero-mount: " $5 " B"}'
