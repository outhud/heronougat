# HeroNougat

Android 7.1.2 (Nougat) for the original **GSM HTC Hero** (2009, Qualcomm MSM7200A, ARMv6), on a mainline Linux
7.3.5 kernel. It installs from ClockworkMod Recovery 2.5.0.7 as one zip, runs from the SD card, and builds HTC's own
vendor files at boot from the user's stock ROM (they are never shipped).

- Kernel source: [heronougat-kernel](https://github.com/outhud/heronougat-kernel) (GPL-2.0)
- Releases and the install guide: see this repository's Releases page
- How to build it yourself: [BUILDING.md](BUILDING.md)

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
- The boot logo uses Noto Sans (SIL Open Font License).
- HTC's files (Wi-Fi firmware, acoustic table, camera and GPU libraries) are not in this repository or in any
  release; the installer copies them from the user's own phone.
