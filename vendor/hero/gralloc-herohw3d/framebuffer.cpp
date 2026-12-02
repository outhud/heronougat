/*
 * Copyright (C) 2008 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <sys/mman.h>

#include <dlfcn.h>

#include <cutils/ashmem.h>
#include <cutils/properties.h>
#include <cutils/log.h>

#include <hardware/hardware.h>
#include <hardware/gralloc.h>

#include <fcntl.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <string.h>
#include <stdlib.h>

#include <cutils/log.h>
#include <cutils/atomic.h>

#ifdef __ANDROID__
#include <linux/fb.h>
#include <poll.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>
#endif

#include "gralloc_priv.h"
#include "gr.h"

/*****************************************************************************/

// Set TARGET_USE_PAN_DISPLAY to true at compile time if the
// board uses FBIOPAN_DISPLAY to setup page flipping, otherwise
// default ioctl to do page-flipping is FBIOPUT_VSCREENINFO.
#ifndef USE_PAN_DISPLAY
#define USE_PAN_DISPLAY 0
#endif

// numbers of buffers for page flipping
#define NUM_BUFFERS 2


enum {
    PAGE_FLIP = 0x00000001,
    LOCKED = 0x00000002
};

struct fb_context_t {
    framebuffer_device_t  device;
};

/*****************************************************************************/

static int fb_setSwapInterval(struct framebuffer_device_t* dev,
            int interval)
{
    fb_context_t* ctx = (fb_context_t*)dev;
    if (interval < dev->minSwapInterval || interval > dev->maxSwapInterval)
        return -EINVAL;
    // FIXME: implement fb_setSwapInterval
    return 0;
}

static int fb_setUpdateRect(struct framebuffer_device_t* dev,
        int l, int t, int w, int h)
{
    if (((w|h) <= 0) || ((l|t)<0))
        return -EINVAL;
        
    fb_context_t* ctx = (fb_context_t*)dev;
    private_module_t* m = reinterpret_cast<private_module_t*>(
            dev->common.module);
    m->info.reserved[0] = 0x54445055; // "UPDT";
    m->info.reserved[1] = (uint16_t)l | ((uint32_t)t << 16);
    m->info.reserved[2] = (uint16_t)(l+w) | ((uint32_t)(t+h) << 16);
    return 0;
}

/*
 * HTC Hero (hero-art stage 6): the framebuffer is two frames in one DRM dumb buffer on /dev/dri/card0
 * (KMS), not /dev/graphics/fb0. Through fbdev, the 7.3 DRM emulation copied every frame into a vmalloc
 * shadow, tracked written pages by faulting them, and pushed the panel only every 50 ms (HZ/20, deferred
 * I/O): two 300 KB copies per frame and at most 20 updates per second (hero-art D53). Here post() is a
 * KMS page flip to the frame SurfaceFlinger just rendered; hero_mddi pushes it to the panel directly from
 * that buffer, and the flip-complete event says when the other frame may be drawn again.
 */
struct drm_state {
    int fd;
    uint32_t crtc, conn, fb[NUM_BUFFERS], handle, pitch;
    drmModeModeInfo mode;
    bool pending, modeset;
    uintptr_t seq;   // flip sequence: a late event of an older flip must not clear a newer one
};
static drm_state g_drm = { -1, 0, 0, {0, 0}, 0, 0, {}, false, false, 0 };

static void flip_done(int, unsigned int, unsigned int, unsigned int, void* data)
{
    if ((uintptr_t)data == g_drm.seq)
        g_drm.pending = false;
}

// Waits for the pending flip. Under boot load the kernel's commit worker took longer than 200 ms
// (s6-b19: "no completion event in 200 ms", then EBUSY), so allow up to `ms`; returns false if still
// pending, and the caller then uses a blocking commit, which waits for the kernel's previous one.
static bool wait_flip(drm_state* d, int ms)
{
    drmEventContext ev;
    memset(&ev, 0, sizeof(ev));
    ev.version = 2;
    ev.page_flip_handler = flip_done;
    while (d->pending) {
        struct pollfd p = { d->fd, POLLIN, 0 };
        if (poll(&p, 1, ms) <= 0) {
            ALOGW("page flip %u: no completion event in %d ms", (unsigned)d->seq, ms);
            return false;
        }
        drmHandleEvent(d->fd, &ev);
    }
    return true;
}

static int fb_post(struct framebuffer_device_t* dev, buffer_handle_t buffer)
{
    if (private_handle_t::validate(buffer) < 0)
        return -EINVAL;
    private_handle_t const* hnd = reinterpret_cast<private_handle_t const*>(buffer);
    private_module_t* m = reinterpret_cast<private_module_t*>(dev->common.module);
    if (!m->framebuffer) return -ENODEV;   // HWC mode: the composer posts
    drm_state* d = &g_drm;
    const size_t frame = m->finfo.line_length * m->info.yres;
    int index;

    if (hnd->flags & private_handle_t::PRIV_FLAGS_FRAMEBUFFER) {
        index = (hnd->base - m->framebuffer->base) / frame;
    } else {
        // not one of our frames: copy it into the frame that is not on the panel
        if (!wait_flip(d, 1000)) return -ETIMEDOUT;
        index = (m->currentBuffer == 0) ? 1 : 0;
        void* src;
        int ret = m->base.lock(&m->base, buffer, GRALLOC_USAGE_SW_READ_RARELY,
                               0, 0, m->info.xres, m->info.yres, &src);
        if (ret) return ret;
        memcpy((void*)(m->framebuffer->base + index * frame), src, frame);
        m->base.unlock(&m->base, buffer);
    }
    // the previous flip must be complete before the next one
    const bool idle = !d->pending || wait_flip(d, 1000);
    if (!d->modeset || !idle) {
        // first frame, or a flip still pending: a blocking commit (waits for the kernel's previous one)
        d->seq++;
        d->pending = false;
        if (drmModeSetCrtc(d->fd, d->crtc, d->fb[index], 0, 0, &d->conn, 1, &d->mode)) {
            ALOGE("drmModeSetCrtc failed: %s", strerror(errno));
            return -errno;
        }
        d->modeset = true;
    } else {
        d->seq++;
        d->pending = true;
        if (drmModePageFlip(d->fd, d->crtc, d->fb[index], DRM_MODE_PAGE_FLIP_EVENT, (void*)d->seq)) {
            d->pending = false;
            ALOGW("drmModePageFlip failed (%s): drmModeSetCrtc instead", strerror(errno));
            if (drmModeSetCrtc(d->fd, d->crtc, d->fb[index], 0, 0, &d->conn, 1, &d->mode))
                return -errno;
        }
    }
    m->currentBuffer = (buffer_handle_t)(intptr_t)index;
    // HWC 1.1 uses synchronous post with no release/retire fences. Do not let
    // SurfaceFlinger recycle a framebuffer target while a flip is in flight.
    if (property_get_bool("ro.hero.gpu", false) && !wait_flip(d, 1000))
        return -ETIMEDOUT;
    return 0;
}

/*****************************************************************************/

int mapFrameBufferLocked(struct private_module_t* module)
{
    if (module->framebuffer)
        return 0;
    drm_state* d = &g_drm;
    d->fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (d->fd < 0) {
        ALOGE("open /dev/dri/card0: %s", strerror(errno));
        return -errno;
    }
    drmModeRes* res = drmModeGetResources(d->fd);
    if (!res)
        return -ENODEV;
    drmModeConnector* c = NULL;
    for (int i = 0; i < res->count_connectors && !c; i++) {
        c = drmModeGetConnector(d->fd, res->connectors[i]);
        if (c && (c->connection != DRM_MODE_CONNECTED || c->count_modes < 1)) {
            drmModeFreeConnector(c);
            c = NULL;
        }
    }
    if (!c || res->count_crtcs < 1) {
        ALOGE("no connected connector or no crtc");
        return -ENODEV;
    }
    d->conn = c->connector_id;
    d->mode = c->modes[0];
    d->crtc = res->crtcs[0];
    const uint32_t w = d->mode.hdisplay, h = d->mode.vdisplay;

    // hero-art stage 13h: the two frames come from the msm_hw3d pool when there is one (a carve-out outside
    // the kernel's RAM), else from a DRM dumb buffer, which needs an order-8 contiguous block from the page
    // allocator and failed after hours of uptime (main agent, s13-b1: SurfaceFlinger abort loop)
    struct { uint32_t handle, pitch; uint64_t size; } cd = { 0, w * 2, 0 };
    void* vaddr = MAP_FAILED;
    size_t fbSize = 0;
    {
        struct { uint32_t size, flags; int32_t fd; uint32_t offset; } a = { w * 2 * h * NUM_BUFFERS, 1, -1, 0 };
        int pool = open("/dev/msm_hw3dm", O_RDWR | O_CLOEXEC);   // flag 1: EBI (scanout), pending-hwc/0002
        bool got = pool >= 0 && ioctl(pool, _IOWR('h', 0x83, a), &a) == 0;
        if (!got && pool >= 0 && errno == EINVAL) { a.flags = 0; got = ioctl(pool, _IOWR('h', 0x83, a), &a) == 0; }
        if (got) {
            if (!drmPrimeFDToHandle(d->fd, a.fd, &cd.handle)) {
                cd.size = a.size; fbSize = roundUpToPageSize(a.size);
                vaddr = mmap(0, fbSize, PROT_READ | PROT_WRITE, MAP_SHARED, a.fd, 0);
                if (vaddr != MAP_FAILED) ALOGI("framebuffer from the hw3d pool (EBI %#x)", a.offset);
            }
            close(a.fd);   // the GEM handle and the mapping keep the buffer
        }
        if (pool >= 0) close(pool);
    }
    if (vaddr == MAP_FAILED) {
        struct drm_mode_create_dumb cdd;
        memset(&cdd, 0, sizeof(cdd));
        cdd.width = w; cdd.height = h * NUM_BUFFERS; cdd.bpp = 16;
        if (drmIoctl(d->fd, DRM_IOCTL_MODE_CREATE_DUMB, &cdd)) {
            ALOGE("CREATE_DUMB %ux%u: %s", w, h * NUM_BUFFERS, strerror(errno));
            return -errno;
        }
        cd.handle = cdd.handle; cd.pitch = cdd.pitch; cd.size = cdd.size;
        struct drm_mode_map_dumb md;
        memset(&md, 0, sizeof(md));
        md.handle = cd.handle;
        if (drmIoctl(d->fd, DRM_IOCTL_MODE_MAP_DUMB, &md))
            return -errno;
        fbSize = roundUpToPageSize(cd.size);
        vaddr = mmap(0, fbSize, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd, md.offset);
        if (vaddr == MAP_FAILED) {
            ALOGE("mmap dumb buffer: %s", strerror(errno));
            return -errno;
        }
    }
    d->handle = cd.handle; d->pitch = cd.pitch;
    for (int i = 0; i < NUM_BUFFERS; i++) {
        uint32_t handles[4] = { cd.handle }, pitches[4] = { cd.pitch }, offsets[4] = { cd.pitch * h * i };
        if (drmModeAddFB2(d->fd, w, h, DRM_FORMAT_RGB565, handles, pitches, offsets, &d->fb[i], 0)) {
            ALOGE("AddFB2 frame %d: %s", i, strerror(errno));
            return -errno;
        }
    }
    memset(vaddr, 0, fbSize);

    // the fbdev-shaped fields gralloc.cpp and fb_device_open() read
    memset(&module->info, 0, sizeof(module->info));
    memset(&module->finfo, 0, sizeof(module->finfo));
    module->info.xres = module->info.xres_virtual = w;
    module->info.yres = h;
    module->info.yres_virtual = h * NUM_BUFFERS;
    module->info.bits_per_pixel = 16;
    module->info.red.offset = 11; module->info.red.length = 5;
    module->info.green.offset = 5; module->info.green.length = 6;
    module->info.blue.offset = 0; module->info.blue.length = 5;
    module->finfo.line_length = cd.pitch;
    module->finfo.smem_len = fbSize;
    float mmw = c->mmWidth > 0 ? c->mmWidth : w * 25.4f / 160.0f, mmh = c->mmHeight > 0 ? c->mmHeight : h * 25.4f / 160.0f;
    module->xdpi = w * 25.4f / mmw;
    module->ydpi = h * 25.4f / mmh;
    int vrefresh = d->mode.vrefresh > 0 ? d->mode.vrefresh : 60;
    module->fps = vrefresh;
    module->flags = PAGE_FLIP;
    module->numBuffers = NUM_BUFFERS;
    module->bufferMask = 0;
    module->framebuffer = new private_handle_t(dup(d->fd), fbSize, 0);
    module->framebuffer->base = intptr_t(vaddr);
    ALOGI("DRM/KMS framebuffer: %ux%u RGB565, %d frames in one dumb buffer (pitch %u), crtc %u, connector %u, "
          "%.0f dpi, %d Hz", w, h, NUM_BUFFERS, cd.pitch, d->crtc, d->conn, module->xdpi, vrefresh);
    drmModeFreeConnector(c);
    drmModeFreeResources(res);
    return 0;
}

bool hero_hwc_mode();
static int describeMode(struct private_module_t* module)
{
    int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0) return -errno;
    drmModeRes* res = drmModeGetResources(fd);
    drmModeConnector* c = NULL;
    for (int i = 0; res && i < res->count_connectors && !c; i++) {
        c = drmModeGetConnector(fd, res->connectors[i]);
        if (c && (c->connection != DRM_MODE_CONNECTED || c->count_modes < 1)) { drmModeFreeConnector(c); c = NULL; }
    }
    if (!c) { if (res) drmModeFreeResources(res); close(fd); return -ENODEV; }
    const uint32_t w = c->modes[0].hdisplay, h = c->modes[0].vdisplay;
    memset(&module->info, 0, sizeof(module->info));
    memset(&module->finfo, 0, sizeof(module->finfo));
    module->info.xres = module->info.xres_virtual = w;
    module->info.yres = module->info.yres_virtual = h;
    module->info.bits_per_pixel = 16;
    module->finfo.line_length = w * 2;
    float mmw = c->mmWidth > 0 ? c->mmWidth : w * 25.4f / 160.0f, mmh = c->mmHeight > 0 ? c->mmHeight : h * 25.4f / 160.0f;
    module->xdpi = w * 25.4f / mmw; module->ydpi = h * 25.4f / mmh;
    module->fps = c->modes[0].vrefresh > 0 ? c->modes[0].vrefresh : 60;
    drmModeFreeConnector(c); drmModeFreeResources(res); close(fd);
    return 0;
}

static int mapFrameBuffer(struct private_module_t* module)
{
    pthread_mutex_lock(&module->lock);
    int err = mapFrameBufferLocked(module);
    pthread_mutex_unlock(&module->lock);
    return err;
}

/*****************************************************************************/

static int fb_close(struct hw_device_t *dev)
{
    fb_context_t* ctx = (fb_context_t*)dev;
    if (ctx) {
        free(ctx);
    }
    return 0;
}

int fb_device_open(hw_module_t const* module, const char* name,
        hw_device_t** device)
{
    int status = -EINVAL;
    if (!strcmp(name, GRALLOC_HARDWARE_FB0)) {
        /* initialize our state here */
        fb_context_t *dev = (fb_context_t*)malloc(sizeof(*dev));
        memset(dev, 0, sizeof(*dev));

        /* initialize the procs */
        dev->device.common.tag = HARDWARE_DEVICE_TAG;
        dev->device.common.version = 0;
        dev->device.common.module = const_cast<hw_module_t*>(module);
        dev->device.common.close = fb_close;
        dev->device.setSwapInterval = fb_setSwapInterval;
        dev->device.post            = fb_post;
        dev->device.setUpdateRect = 0;

        private_module_t* m = (private_module_t*)module;
        // hwcomposer.herohwc posts frames itself; SurfaceFlinger opens fb0 and closes it again at once, so only
        // describe the mode: the two frames (600 KB of the hw3d pool) would never be used
        status = hero_hwc_mode() ? describeMode(m) : mapFrameBuffer(m);
        if (status >= 0) {
            int stride = m->finfo.line_length / (m->info.bits_per_pixel >> 3);
            int format = (m->info.bits_per_pixel == 32)
                         ? (m->info.red.offset ? HAL_PIXEL_FORMAT_BGRA_8888 : HAL_PIXEL_FORMAT_RGBX_8888)
                         : HAL_PIXEL_FORMAT_RGB_565;
            const_cast<uint32_t&>(dev->device.flags) = 0;
            const_cast<uint32_t&>(dev->device.width) = m->info.xres;
            const_cast<uint32_t&>(dev->device.height) = m->info.yres;
            const_cast<int&>(dev->device.stride) = stride;
            const_cast<int&>(dev->device.format) = format;
            const_cast<float&>(dev->device.xdpi) = m->xdpi;
            const_cast<float&>(dev->device.ydpi) = m->ydpi;
            const_cast<float&>(dev->device.fps) = m->fps;
            const_cast<int&>(dev->device.minSwapInterval) = 1;
            const_cast<int&>(dev->device.maxSwapInterval) = 1;
            *device = &dev->device.common;
        }
    }
    return status;
}
