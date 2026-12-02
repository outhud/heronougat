#!/bin/bash
# tools/busybox/build.sh OUT : the static busybox 1.36.1 HeroNougat ships in /system/xbin (unmodified upstream source,
# this directory's busybox.config). Downloads the release tarball and checks its SHA-256.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd); OUT=$(readlink -m "${1:?usage: build.sh OUT_DIR}"); mkdir -p "$OUT"; cd "$OUT"
T=busybox-1.36.1.tar.bz2; SHA=b8cc24c9574d809e7279c3be349795c5d5ceb6fdf19ca709f80cde50e47de314
[ -f "$T" ] || curl -fLO "https://busybox.net/downloads/$T"
echo "$SHA  $T" | sha256sum -c --quiet
rm -rf busybox-1.36.1; tar xjf "$T"; cp "$HERE/busybox.config" busybox-1.36.1/.config
make -s -C busybox-1.36.1 CROSS_COMPILE=${CROSS_COMPILE:-arm-linux-gnueabi-} EXTRA_CFLAGS=-march=armv5te -j"$(nproc)" busybox
cp busybox-1.36.1/busybox "$OUT/busybox"; echo "busybox: $OUT/busybox"
