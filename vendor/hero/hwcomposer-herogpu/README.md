# Adreno 130 composition without EGLImage

This HWC 1.1 HAL lets Android 7.1 delegate composition to the stock Hero GLES 1
library. SurfaceFlinger's RenderEngine and GLConsumer keep using libagl. The HAL
uploads CPU-readable gralloc buffers to ordinary power-of-two GL textures, draws
layers into a private RGB565 pbuffer, reads pixels back, and presents through
`gralloc.herodrm`. Neither EGLImage nor the Eclair native-window/pmem handle ABI
is needed. Apps remain software drawn.

This first path includes uploads, RGBA readback, conversion to RGB565, and one
copy to KMS. GPU rendering alone is not evidence of a UI speedup. In particular,
a single opaque window may be cheaper on the existing software memcpy path.

## Build and RAM boot

Run from `hero-art`:

```sh
stage6/build-gpu.sh
GPU_HWC=1 GPU_VALIDATE=1 stage6/make-boot.sh \
  aosp/out/hero-stage6/kernel-4/m4build/lts-cd1dfb6-s6-b1a1d2e-20261120T112720Z
```

The private stock library must exist at
`aosp/out/hero-stage6/blobs/libGLES_qcom.so`, or set `GPU_BLOB` to its location.
The packager verifies the stock SHA-256 and makes a private runtime copy with
one ARM branch at file offset `0x10e78` replaced by a NOP. The stock `oem_init`
refuses UID 1000 ("system process, deny GL context"); that UID is precisely
SurfaceFlinger's. No process credentials or device permissions change. Unknown
blob versions are rejected. The original remains untouched; the generated copy
has SHA-256 `fb49202e5a0a8e21f1f89b7c215f523c5e03150e1aa7826d210cff837a0ccee7`.
It is copied into the generated ramdisk, never into tracked source. This is the
same driver already tested by `gltri`; no new kernel or clock settings are used.
The ramdisk bind-mounts its HAL directory before graphics services start. The
system image and userdata image do not need replacing. All processes must use
the matching gralloc: its new handle magic rejects the older layout.

`GPU_VALIDATE=1` runs the pixel tests before SurfaceFlinger opens the GPU and
writes `/dev/herogpu-software.txt` and `/dev/herogpu-hardware.txt` on the phone.
The tests check row pitch, readback orientation, all eight transforms, source
crop, visible-region clipping, NPOT sizes, BGRA and RGBX handling, and blending.
For an established collector/test setup:

```sh
HOOK="$PWD/stage6/phone/hook-herogpu.sh" HOOK_S=1100 BOOT_S=900 \
  stage6/phone/run-s6.sh s6-gpu-hwc-N
```

The existing runner RAM-boots, gathers evidence, and returns to the collector.
The hook records pixel checks, native surface tests, two HeroBench samples and compositor counters.
The native `herogpu-surface-test` submits an opaque RGB565 surface and a
premultiplied RGBA surface through BufferQueue. The hook tests GPU composition,
then `debug.hero.gpu=0` software client composition, then GPU again. This switch
changes composition selection without restarting SurfaceFlinger.
Use a unique run name. Build a normal ramdisk without `GPU_HWC=1` to return to
the software baseline.

## Selection, ownership and fallback

Selection requires `ro.hardware.hwcomposer=herogpu`, `ro.hero.gpu=1`, and
`ro.hardware.gralloc=herodrm`. The private library path defaults to
`/system/lib/hero/libGLES_qcom.so`; the RAM overlay sets `ro.hero.gpu.library` to
`/hero-gpu/libGLES_qcom.so`. Keep the blob outside `/system/lib/egl` so Android's
EGL loader continues to choose libagl. The target SDK is temporarily set to 22
for `dlopen` and restored immediately; no linker policy changes are required.

Prepare chooses the complete stack or software composition for the complete
stack. RGB565, RGBA8888, RGBX8888 and BGRA8888 are supported, with integer crops,
all Android transforms, visible regions, and premultiplied/coverage blending.
Unknown handles, protected buffers, skip layers, invalid geometry, unsupported
formats, excessive texture sizes or more than 16 layers use software. A GPU
failure disables GPU composition for the rest of the session and invalidates
the display to request a fresh software frame. The current stale client target
is never presented after such a failure.

Acquire fences are waited and closed on every set path. Upload, readback and
posting are synchronous, so release/retire fences are -1. KMS post waits for the
flip completion in GPU mode before allowing target reuse. No actual panel vsync
source exists in the current kernel: a sleeping, monotonic 60 Hz thread supplies
HWC callbacks, matching the existing software timing. Blanking uses the existing
verified FBIOBLANK route.

HWC 1.1 client targets default to RGBA8888. Gralloc allocates those in ordinary
memory rather than interpreting them as RGB565 scanout frames. The HAL converts
the software client target to the display format when presenting fallback.

`dumpsys SurfaceFlinger` includes `HeroGpu upload/pbuffer/readback` with GPU,
software and failure counts. Those counts are the integration check: the EGL
renderer string in SurfaceFlinger still describes the software RenderEngine.

Reference: [AOSP hardware composer](https://source.android.com/docs/core/graphics/implement-hwc).
The Android 7.1 contracts used here are in the local
`hardware/libhardware/include/hardware/hwcomposer.h` and `hwcomposer_defs.h`.
