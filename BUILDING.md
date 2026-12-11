# Building HeroNougat

You need a Linux PC with ~150 GB free, Docker, `repo`, git, Python 3 with Pillow and numpy, the Roboto fonts (Ubuntu:
`fonts-roboto-hinted`; the boot logo), `device-tree-compiler` (`fdtput`), `xz`, curl, and an `arm-linux-gnueabi-` cross
compiler (Ubuntu: `gcc-arm-linux-gnueabi`). Paths below are examples.

## 1. The kernel
```
git clone https://github.com/outhud/heronougat-kernel ~/hn/kernel-src
./kernel/build-kernel.sh ~/hn/kernel-src ~/hn/kernel-out
```
This builds `zImage`, the device tree and 78 loadable modules (Wi-Fi, display, GPU, netfilter, ...): the release
kernel must fit the 2.5 MB boot partition with its ramdisk.

## 2. busybox and hero-mount
```
./tools/busybox/build.sh ~/hn/busybox                         # -> ~/hn/busybox/busybox
./tools/hero-mount/build.sh ~/hn/kernel-src ~/hn/hero-mount   # uses the kernel tree's nolibc
```

## 3. Android 7.1.2
```
mkdir ~/hn/aosp && cd ~/hn/aosp
repo init -u https://android.googlesource.com/platform/manifest -b android-7.1.2_r39 --depth=1
repo sync -c -j8
cd -; ./apply-patches.sh ~/hn/aosp
docker build -t hero-art-build:16.04 docker/
export AOSP=~/hn/aosp
docker/run.sh 'source build/envsetup.sh && lunch hero_headless-userdebug && make -j8 systemimage ramdisk'
```
Build these two targets, not the default `make`: the full `droid` goal also compiles AOSP's GPU conformance tests
(dEQP), which need ARMv7 instructions and fail on this ARMv6 target.

## 4. The ART boot image and app odex files (compiled on the PC for the ARM1136)
```
JARS="core-oj core-libart conscrypt okhttp core-junit bouncycastle ext framework telephony-common voip-common ims-common apache-xml org.apache.http.legacy.boot" \
  ./build-boot-image.sh $AOSP/out/hero-stage5/bootimg
./dexpreopt.sh
```

## 5. The release zip
```
BUSYBOX=~/hn/busybox/busybox HERO_MOUNT=~/hn/hero-mount RELVER=1.0-beta1 \
  ./release/make-release.sh ~/hn/kernel-out
```
The zip lands in `out/` (`OUT=` to change). Install it from ClockworkMod 2.5.0.7 (see the release notes). The phone
must still have its stock ROM's files: the installer copies four of them, plus five optional video codec files
(`release/known-vendor.sha256`).
