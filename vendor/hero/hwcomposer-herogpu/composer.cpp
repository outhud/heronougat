#define LOG_TAG "HeroGpu"
// HTC Hero HWC 1.1. Software GL remains SurfaceFlinger's EGL implementation;
// the private GPU context receives uploads rather than EGLImages.
#include "gpu.h"
#include <log/log.h>
#include "../gralloc-herodrm/gralloc_priv.h"
#include <hardware/gralloc.h>
#include <hardware/hwcomposer.h>
#include <cutils/properties.h>
#include <log/log.h>
#include <sync/sync.h>
#include <algorithm>
#include <atomic>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace {
constexpr int64_t kPeriod = 16666667;
struct Composer {
    hwc_composer_device_1_t device = {};
    const gralloc_module_t* gralloc = nullptr;
    framebuffer_device_t* fb = nullptr;
    alloc_device_t* allocator = nullptr;
    buffer_handle_t output = nullptr;
    int stride = 0;
    HeroGpu gpu;
    std::atomic<bool> healthy {true};
    bool useGpu = false;
    pthread_t thread;
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
    bool stop = false, vsync = false;
    const hwc_procs_t* procs = nullptr;
    std::atomic<uint32_t> gpuFrames {0}, softwareFrames {0}, failures {0};
};
Composer* ctx(hwc_composer_device_1_t* dev) { return reinterpret_cast<Composer*>(dev); }

const private_handle_t* describe(buffer_handle_t handle) {
    if (private_handle_t::validate(handle)) return nullptr;
    return static_cast<const private_handle_t*>(handle);
}

bool supported(const Composer* c, const hwc_layer_1_t& l) {
    const auto* h = describe(l.handle);
    if (!h || (l.flags & HWC_SKIP_LAYER) || (h->usage & GRALLOC_USAGE_PROTECTED) ||
        h->width <= 0 || h->height <= 0 || h->stride < h->width ||
        h->width > c->gpu.maxTexture() || h->height > c->gpu.maxTexture() ||
        (l.transform & ~7) || (l.blending != HWC_BLENDING_NONE &&
        l.blending != HWC_BLENDING_PREMULT && l.blending != HWC_BLENDING_COVERAGE)) return false;
    if (h->format != HAL_PIXEL_FORMAT_RGB_565 && h->format != HAL_PIXEL_FORMAT_RGBA_8888 &&
        h->format != HAL_PIXEL_FORMAT_RGBX_8888 && h->format != HAL_PIXEL_FORMAT_BGRA_8888) return false;
    const auto& r = l.sourceCrop;
    const int bpp = h->format == HAL_PIXEL_FORMAT_RGB_565 ? 2 : 4;
    if (int64_t(h->stride) * h->height * bpp > h->size ||
        r.left < 0 || r.top < 0 || r.right > h->width || r.bottom > h->height ||
        r.right <= r.left || r.bottom <= r.top ||
        l.displayFrame.right <= l.displayFrame.left || l.displayFrame.bottom <= l.displayFrame.top ||
        (l.visibleRegionScreen.numRects && !l.visibleRegionScreen.rects)) return false;
    return true;
}

int prepare(hwc_composer_device_1_t* dev, size_t count, hwc_display_contents_1_t** lists) {
    Composer* c = ctx(dev);
    c->useGpu = false;
    if (!count || !lists || !lists[0]) return 0;
    auto* list = lists[0];
    // All-or-nothing preserves Z order and makes fallback independent of driver state.
    bool gpu = c->healthy && property_get_bool("debug.hero.gpu", true) &&
               list->numHwLayers > 1 && list->numHwLayers <= 17;
    for (size_t i = 0; i + 1 < list->numHwLayers; ++i)
        gpu = supported(c, list->hwLayers[i]) && gpu;
    for (size_t i = 0; i + 1 < list->numHwLayers; ++i) {
        list->hwLayers[i].compositionType = gpu ? HWC_OVERLAY : HWC_FRAMEBUFFER;
        list->hwLayers[i].hints = 0;
    }
    c->useGpu = gpu;
    return 0;
}

int waitFence(int& fd) {
    if (fd < 0) return 0;
    int ret = sync_wait(fd, 3000) < 0 ? -errno : 0;
    close(fd); fd = -1;
    return ret;
}

int postTarget(Composer* c, buffer_handle_t target) {
    const auto* h = describe(target);
    if (!h || h->width != int(c->fb->width) || h->height != int(c->fb->height)) return -EINVAL;
    if (h->format == HAL_PIXEL_FORMAT_RGB_565 && h->stride == c->fb->stride)
        return c->fb->post(c->fb, target);
    if (h->format != HAL_PIXEL_FORMAT_RGBA_8888 && h->format != HAL_PIXEL_FORMAT_RGBX_8888 &&
        h->format != HAL_PIXEL_FORMAT_BGRA_8888) return -EINVAL;
    void *src = nullptr, *dst = nullptr;
    int ret = c->gralloc->lock(c->gralloc, target, GRALLOC_USAGE_SW_READ_OFTEN,
                              0, 0, h->width, h->height, &src);
    if (ret) return ret;
    ret = c->gralloc->lock(c->gralloc, c->output, GRALLOC_USAGE_SW_WRITE_OFTEN,
                           0, 0, h->width, h->height, &dst);
    if (!ret) {
        const auto* bytes = static_cast<const uint8_t*>(src);
        auto* out = static_cast<uint16_t*>(dst);
        const int red = h->format == HAL_PIXEL_FORMAT_BGRA_8888 ? 2 : 0;
        const int blue = 2 - red;
        for (int y = 0; y < h->height; ++y) for (int x = 0; x < h->width; ++x) {
            const auto* p = bytes + (y * h->stride + x) * 4;
            out[y * c->stride + x] = ((p[red] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[blue] >> 3);
        }
        ret = c->gralloc->unlock(c->gralloc, c->output);
    }
    const int unlock = c->gralloc->unlock(c->gralloc, target);
    if (ret || unlock) return ret ? ret : unlock;
    return c->fb->post(c->fb, c->output);
}

int set(hwc_composer_device_1_t* dev, size_t count, hwc_display_contents_1_t** lists) {
    Composer* c = ctx(dev);
    if (!lists) return 0;
    int error = 0;
    // Consume every acquire fd even on failure. All accesses and posts complete
    // synchronously, so release and retire fences are -1.
    for (size_t d = 0; d < count; ++d) if (lists[d]) {
        lists[d]->retireFenceFd = -1;
        for (size_t i = 0; i < lists[d]->numHwLayers; ++i) {
            auto& l = lists[d]->hwLayers[i];
            const int ret = waitFence(l.acquireFenceFd);
            if (ret && !error) error = ret;
            l.releaseFenceFd = -1;
        }
    }
    if (error || !count || !lists[0] || !lists[0]->numHwLayers) return error;
    auto* list = lists[0];
    if (!c->useGpu) {
        ++c->softwareFrames;
        auto& target = list->hwLayers[list->numHwLayers - 1];
        return postTarget(c, target.handle);
    }
    bool ok = c->gpu.begin();
    for (size_t i = 0; ok && i + 1 < list->numHwLayers; ++i) {
        const auto& l = list->hwLayers[i];
        const auto* h = describe(l.handle);
        void* src = nullptr;
        ok = h && !c->gralloc->lock(c->gralloc, l.handle, GRALLOC_USAGE_SW_READ_OFTEN,
                                   0, 0, h->width, h->height, &src);
        if (!ok) break;
        ok = c->gpu.draw(i, src, h->width, h->height, h->stride, h->format, l);
        if (c->gralloc->unlock(c->gralloc, l.handle)) ok = false;
    }
    void* dst = nullptr;
    if (ok) {
        ok = !c->gralloc->lock(c->gralloc, c->output, GRALLOC_USAGE_SW_WRITE_OFTEN,
                              0, 0, c->fb->width, c->fb->height, &dst);
        if (ok) {
            ok = c->gpu.readback(static_cast<uint16_t*>(dst), c->stride);
            if (c->gralloc->unlock(c->gralloc, c->output)) ok = false;
        }
    }
    c->gpu.end();
    if (ok) {
        const int ret = c->fb->post(c->fb, c->output);
        if (!ret) { ++c->gpuFrames; return 0; }
        error = ret;
    }
    // The current target is stale when all layers were OVERLAY. Ask SF to
    // compose the next frame in software; never present stale target contents.
    c->healthy = false; ++c->failures;
    ALOGE("HeroGpu composition failed (%d); switching to software", error);
    pthread_mutex_lock(&c->mutex);
    if (c->procs) c->procs->invalidate(c->procs);
    pthread_mutex_unlock(&c->mutex);
    return error ? error : -EIO;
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
    pthread_mutex_lock(&c->mutex); c->vsync = enabled;
    pthread_cond_signal(&c->cond); pthread_mutex_unlock(&c->mutex);
    return 0;
}
void registerProcs(hwc_composer_device_1_t* dev, const hwc_procs_t* procs) {
    auto* c = ctx(dev);
    pthread_mutex_lock(&c->mutex); c->procs = procs;
    pthread_cond_signal(&c->cond); pthread_mutex_unlock(&c->mutex);
}
int blank(hwc_composer_device_1_t*, int disp, int off) {
    if (disp) return -EINVAL;
    int fd = open("/dev/graphics/fb0", O_RDWR | O_CLOEXEC);
    if (fd < 0) return -errno;
    int ret = ioctl(fd, FBIOBLANK, off ? FB_BLANK_POWERDOWN : FB_BLANK_UNBLANK) < 0 ? -errno : 0;
    close(fd); return ret;
}
int query(hwc_composer_device_1_t*, int what, int* value) {
    if (!value) return -EINVAL;
    switch (what) {
        case HWC_BACKGROUND_LAYER_SUPPORTED: *value = 0; return 0;
        case HWC_DISPLAY_TYPES_SUPPORTED: *value = 1 << HWC_DISPLAY_PRIMARY; return 0;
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
            case HWC_DISPLAY_WIDTH: *vals = c->fb->width; break;
            case HWC_DISPLAY_HEIGHT: *vals = c->fb->height; break;
            case HWC_DISPLAY_DPI_X: *vals = c->fb->xdpi * 1000; break;
            case HWC_DISPLAY_DPI_Y: *vals = c->fb->ydpi * 1000; break;
            default: return -EINVAL;
        }
    }
    return 0;
}
void dump(hwc_composer_device_1_t* dev, char* buff, int len) {
    auto* c = ctx(dev);
    snprintf(buff, len, "HeroGpu upload/pbuffer/readback: healthy=%d GPU=%llu software=%llu failures=%llu\n",
             c->healthy.load(), (unsigned long long)c->gpuFrames.load(), (unsigned long long)c->softwareFrames.load(),
             (unsigned long long)c->failures.load());
}
void release(Composer* c) {
    if (c->output) c->allocator->free(c->allocator, c->output);
    if (c->allocator) gralloc_close(c->allocator);
    if (c->fb) framebuffer_close(c->fb);
    pthread_cond_destroy(&c->cond); pthread_mutex_destroy(&c->mutex);
    delete c;
}
int closeDevice(hw_device_t* device) {
    auto* c = reinterpret_cast<Composer*>(device);
    pthread_mutex_lock(&c->mutex); c->stop = true;
    pthread_cond_signal(&c->cond); pthread_mutex_unlock(&c->mutex);
    pthread_join(c->thread, nullptr);
    release(c); return 0;
}
int openDevice(const hw_module_t* module, const char* name, hw_device_t** device) {
    if (!device || strcmp(name, HWC_HARDWARE_COMPOSER)) return -EINVAL;
    if (!property_get_bool("ro.hero.gpu", false)) { ALOGE("HeroGpu property disabled"); return -ENODEV; }
    auto* c = new Composer;
    const hw_module_t* gralloc = nullptr;
    int ret = hw_get_module(GRALLOC_HARDWARE_MODULE_ID, &gralloc);
    if (ret) { release(c); return ret; }
    c->gralloc = reinterpret_cast<const gralloc_module_t*>(gralloc);
    // A matching handle ABI and KMS framebuffer are required.
    char selected[PROPERTY_VALUE_MAX]; property_get("ro.hardware.gralloc", selected, "");
    if (strcmp(selected, "herodrm")) { release(c); return -EINVAL; }
    if ((ret = framebuffer_open(gralloc, &c->fb)) || (ret = gralloc_open(gralloc, &c->allocator))) {
        release(c); return ret;
    }
    char library[PROPERTY_VALUE_MAX];
    property_get("ro.hero.gpu.library", library, "/system/lib/hero/libGLES_qcom.so");
    if (c->fb->format != HAL_PIXEL_FORMAT_RGB_565 || !c->gpu.init(
            library, c->fb->width, c->fb->height)) {
        release(c); return -ENODEV;
    }
    ret = c->allocator->alloc(c->allocator, c->fb->stride, c->fb->height, HAL_PIXEL_FORMAT_RGB_565,
            GRALLOC_USAGE_SW_WRITE_OFTEN | GRALLOC_USAGE_SW_READ_OFTEN, &c->output, &c->stride);
    if (ret) { release(c); return ret; }
    c->device.common.tag = HARDWARE_DEVICE_TAG;
    c->device.common.version = HWC_DEVICE_API_VERSION_1_1;
    c->device.common.module = const_cast<hw_module_t*>(module);
    c->device.common.close = closeDevice;
    c->device.prepare = prepare; c->device.set = set;
    c->device.eventControl = eventControl; c->device.registerProcs = registerProcs;
    c->device.blank = blank; c->device.query = query; c->device.dump = dump;
    c->device.getDisplayConfigs = configs; c->device.getDisplayAttributes = attributes;
    ret = pthread_create(&c->thread, nullptr, vsyncLoop, c);
    if (ret) { release(c); return -ret; }
    *device = &c->device.common;
    return 0;
}
hw_module_methods_t methods = { openDevice };
} // namespace

hwc_module_t HAL_MODULE_INFO_SYM = { {
    HARDWARE_MODULE_TAG, HWC_MODULE_API_VERSION_0_1, HARDWARE_HAL_API_VERSION,
    HWC_HARDWARE_MODULE_ID, "HTC Hero Adreno 130 upload compositor", "hero-art", &methods,
    nullptr, {0}
} };
