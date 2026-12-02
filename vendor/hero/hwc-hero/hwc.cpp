#define LOG_TAG "HeroHwc"
// hwcomposer.herohwc (hero-art stage 13h, HWC.md): HWC 1.2 for the HTC Hero. Layers whose buffers come from the
// msm_hw3d gralloc pool (gralloc.herohw3d) are composed by the Adreno 130 in place (direct textures) straight
// into a pool scanout buffer, which hero_mddi scans out by KMS page flip (PRIME import). Other layers are left
// to SurfaceFlinger (HWC_FRAMEBUFFER) and its client target is composed by the GPU like a layer. Without a
// working GPU the client target is converted on the CPU (always correct, slower).
#include "gpu3d.h"
#include <log/log.h>
#include "../gralloc-herohw3d/gralloc_priv.h"
#include <cutils/properties.h>
#include <hardware/gralloc.h>
#include <hardware/hwcomposer.h>
#include <log/log.h>
#include <sync/sync.h>
#include <atomic>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

namespace {
constexpr int64_t kPeriod = 16666667;
constexpr int kScan = 3;    // the GPU window renders into these in turn
constexpr int kCpu = kScan; // plus one for frames converted on the CPU (fallback)
constexpr int kDirect = kCpu + 1, kDirectN = 4;   // SurfaceFlinger's client targets shown as they are (direct flip)

struct hero_hw3d_alloc { uint32_t size, flags; int32_t fd; uint32_t offset; };
#define HERO_HW3D_ALLOC _IOWR('h', 0x83, struct hero_hw3d_alloc)

struct Scanout { int fd = -1; uint32_t offset = 0, handle = 0, fb = 0; void* map = nullptr; size_t size = 0; };

struct Composer {
    hwc_composer_device_1_t device = {};
    const gralloc_module_t* gralloc = nullptr;
    int w = 320, h = 480, pitch = 320;   // scanout pitch in pixels
    // KMS
    int drm = -1; uint32_t crtc = 0, conn = 0; drmModeModeInfo mode = {};
    bool modeset = false, pending = false, blanked = false; uintptr_t seq = 0;
    bool content = false;   // a frame with a window has been shown (until then the boot logo stays, see set())
    Scanout scan[kScan + 1]; int shown = -1; int pool = -1;
    // direct flip: client targets in the EBI pool imported into KMS (keyed by EBI offset), least recently used out
    struct Direct { int32_t offset = -1; uint32_t pitch = 0, handle = 0, fb = 0; uint64_t used = 0; } direct[kDirectN];
    bool directOn = true; uint32_t ebiPool = 0; uint64_t tick = 0;
    int smallPct = 25;   // hero.hwc.small_pct: a GPU run over SurfaceFlinger layers smaller than this goes to SF
    // the buffer the pending flip replaces is a client target: SurfaceFlinger has it back already and must not
    // draw into it before the flip starts (the panel DMA reads the old buffer until then; no release fences)
    bool replacedTarget = false; int replaced = -1;
    // client targets seen (direct cache entries in use): with 3 or more (ro.hero.hwc_fb_buffers=3, frameworks/native
    // 0008) SurfaceFlinger gets back the one that left the screen a frame earlier, so prepare() need not wait;
    // hazards = frames drawn into the buffer that was still being replaced (would be a possible tear: expect 0)
    int32_t busyOffset = -1; uint64_t hazards = 0; double flipWaitMs = 0;
    // GPU
    Gpu3d gpu; bool gpuOk = false; std::atomic<bool> healthy {true};
    // per frame (prepare -> set)
    enum { kGpuAll, kGpuMixed, kClient } plan = kClient;
    // counters
    std::atomic<uint64_t> fAll {0}, fMixed {0}, fClient {0}, fDirect {0}, fSmall {0}, fCpu {0}, fail {0}, layersGpu {0}, layersSf {0};
    uint64_t flipWaits = 0;
    double gpuMsSum = 0; uint64_t gpuMsN = 0;
    char last[640] = "";   // the last prepared list, for dumpsys
    // vsync
    pthread_t thread; pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER; pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
    bool stop = false, vsync = false; const hwc_procs_t* procs = nullptr;
};
Composer* ctx(hwc_composer_device_1_t* d) { return reinterpret_cast<Composer*>(d); }

const private_handle_t* describe(buffer_handle_t handle) {
    if (!handle || private_handle_t::validate(handle)) return nullptr;
    return static_cast<const private_handle_t*>(handle);
}

// can the GPU sample this layer's buffer in place?
bool gpuLayer(const Composer* c, const hwc_layer_1_t& l) {
    const auto* h = describe(l.handle);
    if (!h || !(h->flags & private_handle_t::PRIV_FLAGS_HW3D) || h->gpu_offset < 0 || (l.flags & HWC_SKIP_LAYER) ||
        (l.transform & ~7)) return false;
    if (h->format != HAL_PIXEL_FORMAT_RGB_565 && h->format != HAL_PIXEL_FORMAT_RGBA_8888 &&
        h->format != HAL_PIXEL_FORMAT_RGBX_8888) return false;
    // RGBX has an undefined alpha byte: only opaque, unblended
    if (h->format == HAL_PIXEL_FORMAT_RGBX_8888 && (l.blending != HWC_BLENDING_NONE || l.planeAlpha != 255)) return false;
    if (l.blending != HWC_BLENDING_NONE && l.blending != HWC_BLENDING_PREMULT && l.blending != HWC_BLENDING_COVERAGE) return false;
    if (h->stride & (h->stride - 1)) return false;   // direct textures need a power-of-two pitch
    const auto& r = l.sourceCrop; const auto& d = l.displayFrame;
    return r.left >= 0 && r.top >= 0 && r.right <= h->width && r.bottom <= h->height && r.right > r.left &&
           r.bottom > r.top && d.right > d.left && d.bottom > d.top && d.left >= -c->w && d.top >= -c->h &&
           d.right <= 2 * c->w && d.bottom <= 2 * c->h;
}

bool waitFlip(Composer* c, int ms);

int prepare(hwc_composer_device_1_t* dev, size_t count, hwc_display_contents_1_t** lists) {
    Composer* c = ctx(dev);
    if (!count || !lists || !lists[0]) return 0;
    auto* list = lists[0];
    const size_t n = list->numHwLayers ? list->numHwLayers - 1 : 0;   // the last one is the client target
    const bool gpu = c->gpuOk && c->healthy && !c->blanked && property_get_bool("debug.hero.hwc", true);
    // The GPU takes the longest TOP run of layers it can sample (translucent windows: status bar, launcher,
    // dialogs); SurfaceFlinger composes the layers below it into the client target, which the GPU draws
    // first and opaque. (The client target's alpha from PixelFlinger is unusable for blending, s13h-k3, so it
    // never goes on top of GPU layers; opaque bottom windows usually stay in ashmem and cost SurfaceFlinger a
    // 1:1 copy, ro.hero.drawtex.)
    size_t first = n;
    if (gpu) while (first > 0 && n - first < 15 && gpuLayer(c, list->hwLayers[first - 1])) first--;
    for (size_t i = 0; i < n; ++i) {
        auto& l = list->hwLayers[i];
        if (l.compositionType == HWC_FRAMEBUFFER_TARGET) continue;
        l.compositionType = i >= first ? HWC_OVERLAY : HWC_FRAMEBUFFER;
        l.hints = 0;
    }
    // A small GPU run over layers SurfaceFlinger composes anyway (the status bar over a full-screen app: 320x24 over
    // 320x480, s13h-k10's commonest list) costs a GPU copy of the whole client target to save SurfaceFlinger a
    // blend of a few thousand pixels: give it to SurfaceFlinger too, and the frame is flipped as SF drew it (s13h-k11:
    // HeroBench -6 % with the copy).
    if (first > 0 && first < n && c->directOn) {
        int64_t area = 0;
        for (size_t i = first; i < n; ++i) {
            const auto& d = list->hwLayers[i].displayFrame;
            const int64_t x0 = d.left < 0 ? 0 : d.left, y0 = d.top < 0 ? 0 : d.top;
            const int64_t x1 = d.right > c->w ? c->w : d.right, y1 = d.bottom > c->h ? c->h : d.bottom;
            if (x1 > x0 && y1 > y0) area += (x1 - x0) * (y1 - y0);
        }
        if (area * 100 < int64_t(c->w) * c->h * c->smallPct) {
            for (size_t i = first; i < n; ++i) list->hwLayers[i].compositionType = HWC_FRAMEBUFFER;
            first = n; c->fSmall++;
        }
    }
    const size_t run = n - first;
    {   // for dumpsys: composition, buffer place, format, transform, blending, alpha of each layer
        size_t o = 0;
        for (size_t i = 0; i < n && o < sizeof c->last - 80; ++i) {
            const auto& l = list->hwLayers[i]; const auto* h = describe(l.handle);
            o += snprintf(c->last + o, sizeof c->last - o, "  %s %s%#x f%d %dx%d/p%d tr%u bl%#x a%u\n",
                          l.compositionType == HWC_OVERLAY ? "GPU" : "SF ", h && (h->flags & private_handle_t::PRIV_FLAGS_HW3D) ? "pool:" : "ashmem:",
                          h ? h->gpu_offset : -1, h ? h->format : -1, h ? h->width : 0, h ? h->height : 0, h ? h->stride : 0,
                          l.transform, l.blending, l.planeAlpha);
        }
    }
    c->plan = !gpu ? Composer::kClient : run == n && n ? Composer::kGpuAll : run ? Composer::kGpuMixed : Composer::kClient;
    // SurfaceFlinger draws its client target after prepare(): if the buffer it gets may still be on its way to
    // the panel (a direct flip replaced it and that flip has not started), wait for the flip first
    c->busyOffset = -1;
    if (c->pending && c->replacedTarget && c->plan != Composer::kGpuAll) {
        int targets = 0; for (const auto& d : c->direct) targets += d.fb != 0;
        if (targets >= 3) c->busyOffset = c->direct[c->replaced - kDirect].offset;
        else {
            timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
            c->flipWaits++; waitFlip(c, 1000);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            c->flipWaitMs += (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
        }
    }
    return 0;
}

int waitFence(int& fd) {
    if (fd < 0) return 0;
    int ret = sync_wait(fd, 3000) < 0 ? -errno : 0;
    close(fd); fd = -1;
    return ret;
}

void flipDone(int, unsigned, unsigned, unsigned, void* data) {
    Composer* c = static_cast<Composer*>(data);
    c->pending = false;
}
bool waitFlip(Composer* c, int ms) {
    drmEventContext ev = {}; ev.version = 2; ev.page_flip_handler = flipDone;
    while (c->pending) {
        pollfd p = { c->drm, POLLIN, 0 };
        if (poll(&p, 1, ms) <= 0) { ALOGW("page flip: no completion in %d ms", ms); return false; }
        drmHandleEvent(c->drm, &ev);
    }
    return true;
}
uint32_t fbOf(const Composer* c, int i) { return i >= kDirect ? c->direct[i - kDirect].fb : c->scan[i].fb; }

// shows scan[i] (or direct[i - kDirect]); waits for the previous flip first, so the buffer before that is free
// for the next frame. A blocking SetCrtc returns after the transfer: nothing is pending then.
int present(Composer* c, int i) {
    const bool idle = !c->pending || waitFlip(c, 1000);
    const uint32_t fb = fbOf(c, i);
    if (!c->modeset || !idle) {
        c->pending = false;
        if (drmModeSetCrtc(c->drm, c->crtc, fb, 0, 0, &c->conn, 1, &c->mode)) return -errno;
        c->modeset = true;
    } else {
        c->pending = true;
        if (drmModePageFlip(c->drm, c->crtc, fb, DRM_MODE_PAGE_FLIP_EVENT, c)) {
            c->pending = false;
            if (drmModeSetCrtc(c->drm, c->crtc, fb, 0, 0, &c->conn, 1, &c->mode)) return -errno;
        }
    }
    c->replacedTarget = c->shown >= kDirect && c->shown != i;
    c->replaced = c->replacedTarget ? c->shown : -1;
    c->shown = i;
    if (i >= kDirect) return 0;
    // debug.hero.hwc.dump=1: the frame just shown, RGB565 (pitch x height), to /data/local/tmp/hwc/ (HWC.md)
    char v[PROPERTY_VALUE_MAX];
    if (property_get("debug.hero.hwc.dump", v, "0") > 0 && v[0] == '1' && c->scan[i].map) {
        static int seq;
        struct { uint64_t flags; } sy = { 0 | 1 };   // DMA_BUF_SYNC_START | READ: drop stale cache lines
        ioctl(c->scan[i].fd, _IOW('b', 0, uint64_t), &sy);
        char path[96];
        snprintf(path, sizeof path, "/data/local/tmp/hwc/dump-%d-%s.raw", seq++,
                 c->plan == Composer::kGpuAll ? "gpu" : c->plan == Composer::kGpuMixed ? "mixed" : "client");
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) { ssize_t w = write(fd, c->scan[i].map, size_t(c->pitch) * c->h * 2); (void)w; close(fd); }
        sy.flags = 4 | 1; ioctl(c->scan[i].fd, _IOW('b', 0, uint64_t), &sy);
        property_set("debug.hero.hwc.dump", "0");
        ALOGI("dumped %s (%s)", path, fd >= 0 ? "ok" : strerror(errno));
    }
    return 0;
}

Gpu3dLayer describeLayer(const hwc_layer_1_t& l, const private_handle_t* h) {
    Gpu3dLayer g;
    g.offset = h->gpu_offset; g.pitch = h->stride; g.rows = h->height; g.format = h->format;
    g.u0 = l.sourceCrop.left; g.v0 = l.sourceCrop.top; g.u1 = l.sourceCrop.right; g.v1 = l.sourceCrop.bottom;
    g.x0 = l.displayFrame.left; g.y0 = l.displayFrame.top; g.x1 = l.displayFrame.right; g.y1 = l.displayFrame.bottom;
    g.transform = l.transform; g.blending = l.blending; g.alpha = l.planeAlpha;
    return g;
}

int allocScan(Composer* c, int i);

// the client target converted into the scanout buffer on the CPU (no GPU, or after a GPU failure)
int cpuCompose(Composer* c, buffer_handle_t target, int i) {
    const auto* h = describe(target);
    if (!h || h->width != c->w || h->height != c->h) return -EINVAL;
    void* src = nullptr;
    int ret = c->gralloc->lock(c->gralloc, target, GRALLOC_USAGE_SW_READ_OFTEN, 0, 0, h->width, h->height, &src);
    if (ret) return ret;
    auto* out = static_cast<uint16_t*>(c->scan[i].map);
    if (h->format == HAL_PIXEL_FORMAT_RGB_565) {
        for (int y = 0; y < c->h; ++y) memcpy(out + y * c->pitch, static_cast<const uint16_t*>(src) + y * h->stride, c->w * 2);
    } else {
        const auto* bytes = static_cast<const uint8_t*>(src);
        for (int y = 0; y < c->h; ++y) for (int x = 0; x < c->w; ++x) {
            const auto* p = bytes + (y * h->stride + x) * 4;
            out[y * c->pitch + x] = ((p[0] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[2] >> 3);
        }
    }
    c->gralloc->unlock(c->gralloc, target);
    return 0;
}

// the client target as a KMS framebuffer (PRIME import of its pool dma-buf), or -1. Only RGB565 full-screen
// targets in the EBI part of the pool (MDP DMA2 scanning SMI is untested).
int directFb(Composer* c, const private_handle_t* h) {
    if (!c->directOn || !h || !(h->flags & private_handle_t::PRIV_FLAGS_HW3D) || h->format != HAL_PIXEL_FORMAT_RGB_565 ||
        h->width != c->w || h->height != c->h || h->gpu_offset < 0 || h->stride < c->w ||
        uint64_t(h->gpu_offset) + uint64_t(h->stride) * h->height * 2 > c->ebiPool) return -1;
    int k = -1;
    for (int j = 0; j < kDirectN; ++j)
        if (c->direct[j].offset == h->gpu_offset && c->direct[j].pitch == uint32_t(h->stride) * 2) { k = j; break; }
    if (k < 0) {   // a free entry, else the least recently used one that is not shown
        for (int j = 0; j < kDirectN; ++j) {
            if (kDirect + j == c->shown) continue;
            if (k < 0 || c->direct[j].used < c->direct[k].used) k = j;
        }
        if (k < 0) return -1;
        auto& d = c->direct[k];
        if (d.fb) {
            if (c->pending) waitFlip(c, 1000);   // the buffer the pending flip replaces may be this one
            drmModeRmFB(c->drm, d.fb);
            drm_gem_close gc = {}; gc.handle = d.handle; drmIoctl(c->drm, DRM_IOCTL_GEM_CLOSE, &gc);
            d = Composer::Direct();
        }
        uint32_t handle = 0, fb = 0;
        if (drmPrimeFDToHandle(c->drm, h->fd, &handle)) { ALOGE("direct flip: PRIME import: %s", strerror(errno)); return -1; }
        uint32_t handles[4] = { handle }, pitches[4] = { uint32_t(h->stride) * 2 }, offsets[4] = { 0 };
        if (drmModeAddFB2(c->drm, c->w, c->h, DRM_FORMAT_RGB565, handles, pitches, offsets, &fb, 0)) {
            ALOGE("direct flip: AddFB2: %s", strerror(errno));
            drm_gem_close gc = {}; gc.handle = handle; drmIoctl(c->drm, DRM_IOCTL_GEM_CLOSE, &gc);
            return -1;
        }
        d.offset = h->gpu_offset; d.pitch = pitches[0]; d.handle = handle; d.fb = fb;
        ALOGI("direct flip: client target EBI %#x pitch %u -> fb %u", d.offset, d.pitch, fb);
    }
    c->direct[k].used = ++c->tick;
    return k;
}

int set(hwc_composer_device_1_t* dev, size_t count, hwc_display_contents_1_t** lists) {
    Composer* c = ctx(dev);
    if (!lists) return 0;
    int error = 0;
    // every acquire fence is consumed; composition is synchronous (the GPU interrupt is waited for inside
    // eglSwapBuffers), so release and retire fences are -1
    for (size_t d = 0; d < count; ++d) if (lists[d]) {
        lists[d]->retireFenceFd = -1;
        for (size_t i = 0; i < lists[d]->numHwLayers; ++i) {
            auto& l = lists[d]->hwLayers[i];
            const int ret = waitFence(l.acquireFenceFd);
            if (ret && !error) error = ret;
            l.releaseFenceFd = -1;
        }
    }
    if (!count || !lists[0] || !lists[0]->numHwLayers || c->blanked) return error;
    auto* list = lists[0];
    // Boot logo (HeroNougat, owner 2026-12-02): ramdisk hero-splash.sh puts it on the fbdev at post-fs-data and
    // SurfaceFlinger's first frames are empty (black) until the lock screen exists, ~2 min later. Until the first
    // frame with a window nothing is flipped, so the logo stays. hero.hwc.bootlogo=0: the old behaviour.
    if (!c->content) {
        if (list->numHwLayers <= 1 && property_get_bool("hero.hwc.bootlogo", true)) return error;
        c->content = true;
        ALOGI("first frame with a window: the boot logo is replaced");
    }
    const auto& target = list->hwLayers[list->numHwLayers - 1];
    // the next scanout buffer is the one after the shown one (the window renders into them in turn)
    const int next = Gpu3dCurrentTarget();
    if (next == c->shown) { ALOGE("next scanout buffer is on screen"); return -EIO; }
    if (c->busyOffset >= 0) {
        const auto* th = describe(target.handle);
        if (th && th->gpu_offset == c->busyOffset) c->hazards++;
    }
    if (c->plan != Composer::kClient) {
        bool ok = c->gpu.begin(c->scan[next].offset, c->pitch);
        size_t gl = 0, sf = 0;
        const size_t n = list->numHwLayers - 1;
        const auto* th = describe(target.handle);
        const bool targetOk = th && (th->flags & private_handle_t::PRIV_FLAGS_HW3D) && !(th->stride & (th->stride - 1));
        bool clientBelow = false;
        for (size_t i = 0; i < n; ++i) if (list->hwLayers[i].compositionType == HWC_FRAMEBUFFER) { clientBelow = true; sf++; }
        if (ok && (clientBelow || n == 0)) {   // the client target first, opaque (covers the screen)
            if (!targetOk) ok = false;
            else {
                hwc_layer_1_t t = target; t.blending = HWC_BLENDING_NONE; t.planeAlpha = 255; t.transform = 0;
                t.sourceCrop = { 0, 0, c->w, c->h }; t.displayFrame = { 0, 0, c->w, c->h };
                ok = c->gpu.draw(describeLayer(t, th));
            }
        } else if (ok) {   // all on the GPU: black wherever the bottom layer leaves a gap, as SurfaceFlinger
            const auto& b = list->hwLayers[0];
            const bool covers = b.blending == HWC_BLENDING_NONE && b.planeAlpha == 255 && b.displayFrame.left <= 0 &&
                b.displayFrame.top <= 0 && b.displayFrame.right >= c->w && b.displayFrame.bottom >= c->h;
            if (!covers) ok = c->gpu.clear();
        }
        for (size_t i = 0; ok && i < n; ++i) {
            const auto& l = list->hwLayers[i];
            if (l.compositionType == HWC_OVERLAY) { ok = c->gpu.draw(describeLayer(l, describe(l.handle))); gl++; }
        }
        if (ok) ok = c->gpu.finish();
        if (ok) {
            c->gpuMsSum += c->gpu.lastMs(); c->gpuMsN++;
            c->layersGpu += gl; c->layersSf += sf;
            (c->plan == Composer::kGpuAll ? c->fAll : c->fMixed)++;
            return present(c, next);
        }
        // never show a stale or partial frame: ask SurfaceFlinger for a client-composed one
        c->healthy = false; c->fail++;
        ALOGE("GPU composition failed; client composition from now on");
        pthread_mutex_lock(&c->mutex);
        if (c->procs) c->procs->invalidate(c->procs);
        pthread_mutex_unlock(&c->mutex);
        return -EIO;
    }
    c->fClient++;
    {   // nothing for the GPU to do: SurfaceFlinger's frame goes to the panel as it is (no copy)
        const int k = directFb(c, describe(target.handle));
        if (k >= 0) {
            c->fDirect++;
            char v[PROPERTY_VALUE_MAX];   // debug.hero.hwc.dump=1 (as present()): the client target shown as it is
            if (property_get("debug.hero.hwc.dump", v, "0") > 0 && v[0] == '1') {
                const auto* th = describe(target.handle); void* src = nullptr;
                if (!c->gralloc->lock(c->gralloc, target.handle, GRALLOC_USAGE_SW_READ_OFTEN, 0, 0, th->width, th->height, &src)) {
                    static int dseq;
                    char path[96]; snprintf(path, sizeof path, "/data/local/tmp/hwc/dump-direct-%d-p%d.raw", dseq++, th->stride);
                    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
                    if (fd >= 0) { ssize_t w = write(fd, src, size_t(th->stride) * th->height * 2); (void)w; close(fd); }
                    c->gralloc->unlock(c->gralloc, target.handle);
                    ALOGI("dumped %s", path);
                }
                property_set("debug.hero.hwc.dump", "0");
            }
            return present(c, kDirect + k);
        }
    }
    if (c->gpuOk && c->healthy) {   // client target on the GPU (a conversion to RGB565 and a copy)
        const auto* th = describe(target.handle);
        if (th && (th->flags & private_handle_t::PRIV_FLAGS_HW3D) && !(th->stride & (th->stride - 1)) &&
            c->gpu.begin(c->scan[next].offset, c->pitch)) {
            hwc_layer_1_t t = target; t.blending = HWC_BLENDING_NONE; t.planeAlpha = 255; t.transform = 0;
            t.sourceCrop = { 0, 0, c->w, c->h }; t.displayFrame = { 0, 0, c->w, c->h };
            if (c->gpu.draw(describeLayer(t, th)) && c->gpu.finish()) return present(c, next);
        }
    }
    // the CPU buffer: the window owns the ring (its next target is fixed until its next swap)
    c->fCpu++;
    if (c->scan[kCpu].fd < 0) { int e = allocScan(c, kCpu); if (e) return e; }
    if (c->shown == kCpu) waitFlip(c, 1000);
    int ret = cpuCompose(c, target.handle, kCpu);
    return ret ? ret : present(c, kCpu);
}

void* vsyncLoop(void* data) {
    Composer* c = static_cast<Composer*>(data);
    pthread_mutex_lock(&c->mutex);
    while (!c->stop) {
        while (!c->stop && (!c->vsync || !c->procs)) pthread_cond_wait(&c->cond, &c->mutex);
        if (c->stop) break;
        pthread_mutex_unlock(&c->mutex);
        timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
        int64_t ns = int64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
        ns = (ns / kPeriod + 1) * kPeriod;
        t.tv_sec = ns / 1000000000; t.tv_nsec = ns % 1000000000;
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, nullptr) == EINTR) {}
        pthread_mutex_lock(&c->mutex);
        if (!c->stop && c->vsync && c->procs) c->procs->vsync(c->procs, 0, ns);
    }
    pthread_mutex_unlock(&c->mutex);
    return nullptr;
}
int eventControl(hwc_composer_device_1_t* dev, int disp, int event, int enabled) {
    if (disp || event != HWC_EVENT_VSYNC || (enabled != 0 && enabled != 1)) return -EINVAL;
    auto* c = ctx(dev);
    pthread_mutex_lock(&c->mutex); c->vsync = enabled; pthread_cond_signal(&c->cond); pthread_mutex_unlock(&c->mutex);
    return 0;
}
void registerProcs(hwc_composer_device_1_t* dev, const hwc_procs_t* procs) {
    auto* c = ctx(dev);
    pthread_mutex_lock(&c->mutex); c->procs = procs; pthread_cond_signal(&c->cond); pthread_mutex_unlock(&c->mutex);
}
// screen off: the CRTC off (hero_mddi sleeps the panel and cuts its power, LTS C8); on: the shown frame again
int blank(hwc_composer_device_1_t* dev, int disp, int off) {
    auto* c = ctx(dev);
    if (disp) return -EINVAL;
    if (off) {
        waitFlip(c, 1000);
        c->blanked = true;
        if (drmModeSetCrtc(c->drm, c->crtc, 0, 0, 0, nullptr, 0, nullptr)) return -errno;
        c->modeset = false;
    } else {
        c->blanked = false;
        if (c->shown >= 0) {
            if (drmModeSetCrtc(c->drm, c->crtc, fbOf(c, c->shown), 0, 0, &c->conn, 1, &c->mode)) return -errno;
            c->modeset = true;
        }
        pthread_mutex_lock(&c->mutex);
        if (c->procs) c->procs->invalidate(c->procs);
        pthread_mutex_unlock(&c->mutex);
    }
    return 0;
}
int query(hwc_composer_device_1_t*, int what, int* value) {
    if (!value) return -EINVAL;
    switch (what) {
        case HWC_BACKGROUND_LAYER_SUPPORTED: *value = 0; return 0;
        case HWC_VSYNC_PERIOD: *value = kPeriod; return 0;
        case HWC_DISPLAY_TYPES_SUPPORTED: *value = HWC_DISPLAY_PRIMARY_BIT; return 0;
        default: return -EINVAL;
    }
}
int configs(hwc_composer_device_1_t*, int disp, uint32_t* cfg, size_t* num) {
    if (disp || !num) return -EINVAL;
    if (*num && cfg) cfg[0] = 0;
    *num = 1; return 0;
}
int attributes(hwc_composer_device_1_t* dev, int disp, uint32_t cfg, const uint32_t* attrs, int32_t* vals) {
    if (disp || cfg || !attrs || !vals) return -EINVAL;
    auto* c = ctx(dev);
    for (; *attrs != HWC_DISPLAY_NO_ATTRIBUTE; ++attrs, ++vals) {
        switch (*attrs) {
            case HWC_DISPLAY_VSYNC_PERIOD: *vals = kPeriod; break;
            case HWC_DISPLAY_WIDTH: *vals = c->w; break;
            case HWC_DISPLAY_HEIGHT: *vals = c->h; break;
            case HWC_DISPLAY_DPI_X: case HWC_DISPLAY_DPI_Y: *vals = 160000; break;
            default: return -EINVAL;
        }
    }
    return 0;
}
void dump(hwc_composer_device_1_t* dev, char* buff, int len) {
    auto* c = ctx(dev);
    char pool[160] = "";
    int fd = open("/sys/devices/platform/soc/a0000000.gpu/pool", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { ssize_t r = read(fd, pool, sizeof pool - 1); if (r > 0) pool[r] = 0; close(fd); }
    snprintf(buff, len, "HeroHwc: gpu=%d healthy=%d renderer=%s frames gpu-all=%llu gpu-mixed=%llu client=%llu direct=%llu small-to-sf=%llu cpu=%llu "
             "failures=%llu layers gpu=%llu sf=%llu gpu-ms avg=%.2f flip-waits=%llu (%.1f ms avg) hazards=%llu\n  pool: %s",
             c->gpuOk, c->healthy.load(), c->gpu.renderer, (unsigned long long)c->fAll.load(),
             (unsigned long long)c->fMixed.load(), (unsigned long long)c->fClient.load(), (unsigned long long)c->fDirect.load(), (unsigned long long)c->fSmall.load(), (unsigned long long)c->fCpu.load(),
             (unsigned long long)c->fail.load(), (unsigned long long)c->layersGpu.load(), (unsigned long long)c->layersSf.load(),
             c->gpuMsN ? c->gpuMsSum / c->gpuMsN : 0.0, (unsigned long long)c->flipWaits, c->flipWaits ? c->flipWaitMs / c->flipWaits : 0.0, (unsigned long long)c->hazards, pool[0] ? pool : "?\n");
    size_t used = strlen(buff);
    if (used + 1 < size_t(len)) snprintf(buff + used, len - used, "  last list:\n%s", c->last);
}

// a scanout buffer from the pool (EBI), imported into KMS
int allocScan(Composer* c, int i) {
    Scanout& s = c->scan[i];
    // in EBI (flag 1, kernel pending-hwc/0002; older kernels: EBI only, flags must be 0)
    hero_hw3d_alloc a = { uint32_t(c->pitch * c->h * 2), 1, -1, 0 };
    if (ioctl(c->pool, HERO_HW3D_ALLOC, &a) < 0 && (errno != EINVAL || (a.flags = 0, ioctl(c->pool, HERO_HW3D_ALLOC, &a) < 0)))
        return -errno;
    s.fd = a.fd; s.offset = a.offset; s.size = a.size;
    s.map = mmap(nullptr, s.size, PROT_READ | PROT_WRITE, MAP_SHARED, s.fd, 0);
    if (s.map == MAP_FAILED) { s.map = nullptr; return -errno; }
    if (drmPrimeFDToHandle(c->drm, s.fd, &s.handle)) return -errno;
    uint32_t handles[4] = { s.handle }, pitches[4] = { uint32_t(c->pitch * 2) }, offsets[4] = { 0 };
    if (drmModeAddFB2(c->drm, c->w, c->h, DRM_FORMAT_RGB565, handles, pitches, offsets, &s.fb, 0)) return -errno;
    return 0;
}

// KMS: connector, mode, and the scanout ring imported from the pool
int initKms(Composer* c) {
    c->drm = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (c->drm < 0) return -errno;
    drmModeRes* res = drmModeGetResources(c->drm);
    if (!res || res->count_crtcs < 1) return -ENODEV;
    drmModeConnector* conn = nullptr;
    for (int i = 0; i < res->count_connectors && !conn; i++) {
        conn = drmModeGetConnector(c->drm, res->connectors[i]);
        if (conn && (conn->connection != DRM_MODE_CONNECTED || conn->count_modes < 1)) { drmModeFreeConnector(conn); conn = nullptr; }
    }
    if (!conn) { drmModeFreeResources(res); return -ENODEV; }
    c->conn = conn->connector_id; c->mode = conn->modes[0]; c->crtc = res->crtcs[0];
    c->w = c->mode.hdisplay; c->h = c->mode.vdisplay;
    drmModeFreeConnector(conn); drmModeFreeResources(res);
    c->pitch = property_get_int32("hero.hwc.pitch", c->w);
    c->pool = open("/dev/msm_hw3dm", O_RDWR | O_CLOEXEC);
    if (c->pool < 0) return -errno;
    for (int i = 0; i < kScan; i++) {   // the CPU buffer only when it is first needed
        int e = allocScan(c, i);
        if (e) return e;
    }
    ALOGI("KMS %dx%d crtc %u connector %u; scanout EBI %#x %#x %#x, pitch %d", c->w, c->h, c->crtc, c->conn,
          c->scan[0].offset, c->scan[1].offset, c->scan[2].offset, c->pitch);
    return 0;
}
int closeDevice(hw_device_t* device) {
    auto* c = reinterpret_cast<Composer*>(device);
    pthread_mutex_lock(&c->mutex); c->stop = true; pthread_cond_signal(&c->cond); pthread_mutex_unlock(&c->mutex);
    pthread_join(c->thread, nullptr);
    return 0;   // the scanout buffers stay: SurfaceFlinger closes the HWC only when it exits
}

int openDevice(const hw_module_t* module, const char* name, hw_device_t** device) {
    if (!device || strcmp(name, HWC_HARDWARE_COMPOSER)) return -EINVAL;
    const hw_module_t* gm = nullptr;
    int ret = hw_get_module(GRALLOC_HARDWARE_MODULE_ID, &gm);
    if (ret) return ret;
    // the handle layout is gralloc.herohw3d's (test sessions load it under another file name)
    if (!strstr(gm->name, "herohw3d")) { ALOGE("needs gralloc.herohw3d, not \"%s\"", gm->name); return -EINVAL; }
    auto* c = new Composer;
    c->gralloc = reinterpret_cast<const gralloc_module_t*>(gm);
    if ((ret = initKms(c))) { ALOGE("KMS/pool setup failed: %s", strerror(-ret)); delete c; return ret; }
    // the GPU path needs the library's EBI reserve to cover the kernel pool
    char lib[PROPERTY_VALUE_MAX]; property_get("hero.hwc.library", lib, "");
    if (!lib[0]) strcpy(lib, access("/odm/lib/herohwc/libGLES_qcom.so", R_OK) ? "/system/lib/herohwc/libGLES_qcom.so"
                                                                              : "/odm/lib/herohwc/libGLES_qcom.so");
    uint32_t poolBytes = 0;
    {   // the kernel's pool size (msm_hw3d.pool_kb on the command line)
        char v[16] = ""; int fd = open("/sys/module/msm_hw3d/parameters/pool_kb", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) { ssize_t r = read(fd, v, sizeof v - 1); if (r > 0) v[r] = 0; close(fd); }
        poolBytes = uint32_t(atoi(v)) << 10;
    }
    c->ebiPool = poolBytes;
    c->directOn = property_get_bool("hero.hwc.direct", true);
    c->smallPct = property_get_int32("hero.hwc.small_pct", 25);
    if (property_get_bool("hero.hwc.gpu", true)) {
        const uint32_t offs[kScan] = { c->scan[0].offset, c->scan[1].offset, c->scan[2].offset };
        Gpu3dSetTargets(offs, kScan);
        const char* why = "";
        if (!poolBytes) why = "msm_hw3d.pool_kb is 0";
        c->gpuOk = poolBytes && c->gpu.init(lib, c->w, c->h, poolBytes, &why);
        if (!c->gpuOk) ALOGE("GPU off (%s): client composition, converted on the CPU", why);
    }
    c->device.common.tag = HARDWARE_DEVICE_TAG;
    c->device.common.version = HWC_DEVICE_API_VERSION_1_2;
    c->device.common.module = const_cast<hw_module_t*>(module);
    c->device.common.close = closeDevice;
    c->device.prepare = prepare; c->device.set = set;
    c->device.eventControl = eventControl; c->device.registerProcs = registerProcs;
    c->device.blank = blank; c->device.query = query; c->device.dump = dump;
    c->device.getDisplayConfigs = configs; c->device.getDisplayAttributes = attributes;
    ret = pthread_create(&c->thread, nullptr, vsyncLoop, c);
    if (ret) { delete c; return -ret; }
    *device = &c->device.common;
    return 0;
}
hw_module_methods_t methods = { openDevice };
} // namespace

hwc_module_t HAL_MODULE_INFO_SYM = { {
    HARDWARE_MODULE_TAG, HWC_MODULE_API_VERSION_0_1, HARDWARE_HAL_API_VERSION,
    HWC_HARDWARE_MODULE_ID, "HTC Hero zero-copy Adreno 130 compositor", "hero-art", &methods,
    nullptr, {0}
} };
