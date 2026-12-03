# hwcomposer.herohwc: zero-copy composition on the Adreno 130 (stage 13h)

Design and measurements: [`../../HWC.md`](../../HWC.md). Parts:

| part | where | role |
|---|---|---|
| kernel pool | `stage6/kernel/0006-0008` (`msm_hw3d.pool_kb=N`, `pool_smi_kb=N`; 0008 the 3D clock per owner) | the first N KiB of the hw3d EBI carve-out as dma-bufs (`HW3D_ALLOC`, `HW3D_BUF_INFO` on `/dev/msm_hw3dm`); hero_mddi imports them for scanout |
| `gralloc.herohw3d` | `stage6/hal/gralloc-herohw3d` | gralloc.herodrm + pool buffers (power-of-two pitch) for anything SurfaceFlinger may compose; ashmem otherwise or when the pool is full; DMA_BUF_IOCTL_SYNC around CPU access; the framebuffer HAL's two frames also from the pool (no order-8 page allocation) |
| `hwcomposer.herohwc` | here | HWC 1.2: the top run of pool layers composed by the GPU (direct textures) over SurfaceFlinger's client target into a pool scanout buffer through a cupcake `egl_native_window_t`, then a KMS page flip; frames with nothing for the GPU are flipped directly |
| library | `stage6/hal/hwc-hero/patch-blob.py uid direct565 reserve=<pool bytes>` | private runtime copy of the stock 2010 library, never in git |

The composer checks that the library's EBI reserve (`GraphicsOEMConfig+48`) covers the kernel pool and
refuses the GPU otherwise; without the GPU it converts the client target on the CPU (correct, slower).
`dumpsys SurfaceFlinger` shows `HeroHwc:` counters (frames all-GPU / mixed / client / CPU, layers, average
GPU time per frame) and the pool's use. `setprop debug.hero.hwc 0` forces client composition.

Default build (HWC.md section 9, since 2026-12-02): `make-boot.sh` (HWC=1) writes `ro.hardware.gralloc=herohw3d`,
`ro.hardware.hwcomposer=herohwc`, `ro.hero.hwc_fb565=1` (RGB565 client target, frameworks/native 0007) and
`ro.hero.hwc_fb_buffers=3` (frameworks/native 0008) and puts `msm_hw3d.pool_kb=6144 msm_hw3d.pool_smi_kb=4096` on
the command line; the modules are in PRODUCT_PACKAGES; `make-images.sh` patches the stock library into
`/system/lib/herohwc/libGLES_qcom.so` (HWC_GLES, outside git). `HWC=0 make-boot.sh` boots the previous path
(gralloc.herodrm, no composer, no pool) with the same system image.

Frames: the top run of pool layers on the GPU over SurfaceFlinger's client target (`gpu-mixed`), all on the GPU
(`gpu-all`), or, when no layer needs the GPU (or the GPU run covers less than `hero.hwc.small_pct`, 25 % of the
screen), SurfaceFlinger's frame page-flipped as it is (`direct`). `hero.hwc.direct=0` turns direct flips off.

Test sessions (no /system change, `phone/hook-hwc2.sh` .. `hook-hwc10.sh`): the files go to the ramdisk's
`/odm/lib/hw` (searched before /system by libhardware) under the names the regular properties select
(`gralloc.herodrm.so`, `hwcomposer.hero.so`), the library to `/odm/lib/herohwc/`, `setprop hero.hwc.active 1;
setprop hero.hwc.fb565 1; setprop hero.hwc.fb_buffers 3`, then `stop; start`.
