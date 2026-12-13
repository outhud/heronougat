# HeroNougat

Android 7.1.2 (Nougat) for the original **GSM HTC Hero** (2009, Qualcomm MSM7200A, ARMv6), on a mainline Linux
7.3.8 kernel. It installs from ClockworkMod Recovery 2.5.0.7 as one zip, runs from the SD card, and builds HTC's own
vendor files at boot from the user's stock ROM (they are never shipped).

- Kernel source: [heronougat-kernel](https://github.com/outhud/heronougat-kernel) (GPL-2.0)
- Releases and the install guide: see this repository's Releases page
- How to build it yourself: [BUILDING.md](BUILDING.md)

## Highlights
**Android's ART runtime ported to ARMv6.** ART, Android's runtime since 5.0, supports only ARMv7 and newer: its
ARM code relies on VFP floating point, Thumb-2 and ARMv7-only instructions. The Hero's ARM1136 is ARMv6 and has no
VFP. HeroNougat ports ART 7.1 to it (`patches/art`, 23 patches):
- **Compiler**: the Optimizing compiler generates ARMv6 code in ARM state (ARMv7 builds use Thumb-2). A new
  soft-float lowering pass turns float and double operations into runtime calls. The assembler gains an ARMv6 mode.
  The boot classpath and apps are compiled ahead of time on the PC (`dexpreopt.sh`), and the JIT, including
  on-stack replacement, runs on the phone.
- **Runtime**: the entry points, the fast assembly interpreter (mterp, with 29 floating-point handlers on core
  registers) and the atomics are rewritten for ARMv6. mterp makes interpreted code 2.2x faster than the portable
  C++ interpreter on the phone.
- **Checked against stock ARMv7**: ART's run-tests and runtime gtests give the same results as on ARMv7. Floating-point
  results are bit-identical (2,325 cases).
- Below ART: an ARMv6 target for the build system and bionic, a fixed libgcc float add/subtract (wrong on subnormal
  numbers), a memfd fallback for ashmem, and ART's image and shared-memory mappings adapted to the ARM1136's
  aliasing caches (16 KB colour alignment).

**The Hero's hardware on a mainline kernel.** The 2009 phone runs Linux 7.3.8 rather than HTC's 2.6.29. Supported
hardware:
- GPU-accelerated composition on the Adreno 130, through HTC's own GLES library.
- Wi-Fi (WPA2) on the TI WL1251.
- Sound through the ADSP, with HTC's acoustic tuning.
- The 5 MP camera with hardware JPEG and a viewfinder scaled by the display controller.
- Hardware video playback (H.264, MPEG-4, H.263) on the video DSP.
- Sensors, GPS, vibration, LEDs and the trackball.

HTC's 2009 libraries (camera, GPU, video codecs) run under Android 7.1. They are copied from the user's own phone
and, where needed, adapted at boot (`hero-vendor`).

## What is in this repository
| Path | What |
|---|---|
| `patches/<project>/` | Changes to android-7.1.2_r39, one `git am` series per AOSP project, one patch per topic (ART on ARMv6 soft-float, bionic, the build system's ARMv6 target, frameworks, system/core, netd, RIL, wpa_supplicant, ...) |
| `apply-patches.sh` | Applies them to a `repo sync`'d tree and links `vendor/hero` into it |
| `vendor/hero/` | The product (`hero_headless.mk`), the device's HALs (audio, camera, GPS, gralloc, GPU composer, lights, sensors, vibrator), `hero-vendor` (HTC's files at boot), resource overlays, and development tools (`dev-packages.txt`, built only with `HERO_DEV=true`) |
| `ramdisk/`, `system-overlay/` | init scripts, fstab, ueventd rules, boot logo script; files added to `/system` |
| `make-boot.sh`, `make-images.sh`, `build-boot-image.sh`, `dexpreopt.sh` | The boot image (2.5 MB boot partition), `system.img`/`userdata.img`, the ART boot image and app odex files, built on the PC |
| `release/` | The recovery installer (`installer/update-binary`), `make-release.sh`, the module loader generator, the boot logo, the list of accepted stock vendor files (SHA-256 only) |
| `kernel/build-kernel.sh` | Builds the kernel tree with `heronougat_defconfig` |
| `tools/` | `hero-mount` (mounts the SD card images at boot; nolibc), `pack.py` (boot.img), busybox build recipe, helpers |
| `docker/` | The Ubuntu 16.04 build container for AOSP 7.1 |

## Licences
- The kernel (separate repository) and busybox: GPL-2.0. busybox is the unmodified 1.36.1 release
  (`tools/busybox/`).
- AOSP and the patches to it: Apache-2.0, as AOSP. `vendor/hero/gps-hero/gb/`: Gingerbread's librpc and loc_api
  (Apache-2.0, Sun RPC, Qualcomm BSD; see their NOTICE files).
- HeroNougat's own code (HALs, tools, scripts, installer): Apache-2.0 ([LICENSE](LICENSE)).
- The boot logo uses Roboto (Apache License 2.0).
- HTC's files (Wi-Fi firmware, acoustic table, camera and GPU libraries) are not in this repository or in any
  release; the installer copies them from the user's own phone.
