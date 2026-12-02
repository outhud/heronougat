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

#include <limits.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/ioctl.h>

#include <cutils/ashmem.h>
#include <cutils/properties.h>
#include <cutils/log.h>
#include <cutils/atomic.h>

#include <hardware/hardware.h>
#include <hardware/gralloc.h>

#include "gralloc_priv.h"
#include "gr.h"

/*****************************************************************************/

// hero-art stage 13h (HWC.md): buffers the composer may sample on the GPU come from the msm_hw3d gralloc
// pool (kernel msm_hw3d.pool_kb, pending-hwc/0001), as dma-bufs with a power-of-two row pitch (the
// Adreno 130's direct textures address rows by shifting). Everything else, or when the pool is full,
// stays ashmem; the composer then leaves that layer to SurfaceFlinger.
struct hero_hw3d_alloc { uint32_t size, flags; int32_t fd; uint32_t offset; };
#define HERO_HW3D_ALLOC _IOWR('h', 0x83, struct hero_hw3d_alloc)

static pthread_once_t sPoolOnce = PTHREAD_ONCE_INIT;
static int sPoolFd = -1;
static bool sHwcPool = false;   // hwcomposer.herohwc composes: FB targets come from the pool too
static void pool_init()
{
    char v[PROPERTY_VALUE_MAX];
    if (!property_get_bool("ro.hero.hw3d_pool", true)) return;
    sPoolFd = open("/dev/msm_hw3dm", O_RDWR | O_CLOEXEC);
    property_get("ro.hardware.hwcomposer", v, "");
    // hero.hwc.active: test sessions load hwcomposer.herohwc by another name (HWC.md)
    sHwcPool = !strcmp(v, "herohwc") || property_get_bool("hero.hwc.active", false);
    ALOGI_IF(sPoolFd >= 0, "hw3d pool: /dev/msm_hw3dm open, FB targets %s", sHwcPool ? "in the pool" : "on KMS dumb buffers");
}

// framebuffer.cpp: in HWC mode SurfaceFlinger opens fb0 only to close it again, so no frames are allocated
bool hero_hwc_mode() { pthread_once(&sPoolOnce, pool_init); return sHwcPool && sPoolFd >= 0; }

static int pot(int n) { int v = 8; while (v < n) v <<= 1; return v; }

// returns 0 and a handle, or an error (the caller falls back to ashmem)
static int gralloc_alloc_pool(alloc_device_t* dev, int width, int height, int format, int usage,
        int bpp, buffer_handle_t* pHandle, int* pStride)
{
    pthread_once(&sPoolOnce, pool_init);
    if (sPoolFd < 0 || width < 1 || height < 1 || width > 1024 || height > 1024 || (usage & GRALLOC_USAGE_PROTECTED))
        return -EINVAL;
    if (format != HAL_PIXEL_FORMAT_RGB_565 && format != HAL_PIXEL_FORMAT_RGBA_8888 && format != HAL_PIXEL_FORMAT_RGBX_8888)
        return -EINVAL;
    if (!(usage & (GRALLOC_USAGE_HW_TEXTURE | GRALLOC_USAGE_HW_COMPOSER | GRALLOC_USAGE_HW_RENDER)) &&
        !((usage & GRALLOC_USAGE_HW_FB) && sHwcPool))
        return -EINVAL;
    // Opaque windows of half the screen or more stay in ashmem (s13h-k2..k4: the 10 MB pool filled up, and
    // the app drew slower in pool memory): the composer leaves them at the bottom to SurfaceFlinger, whose
    // 1:1 copy into an RGB565 client target is cheap, and spends the GPU and the pool on the translucent
    // windows above them. hero.hwc.pool_opaque=1 puts them in the pool too.
    if (!(usage & GRALLOC_USAGE_HW_FB) && (format == HAL_PIXEL_FORMAT_RGB_565 || format == HAL_PIXEL_FORMAT_RGBX_8888) &&
        width * height >= 320 * 240 && !property_get_bool("hero.hwc.pool_opaque", false))
        return -EINVAL;
    const int pitch = pot(width);
    // SurfaceFlinger's client targets in EBI (flag 1): the composer shows them as they are when no layer needs
    // the GPU (direct flip; the MDP scans EBI). Else, or when EBI is full, SMI first (flags 0).
    const bool fb = (usage & GRALLOC_USAGE_HW_FB) && sHwcPool;
    struct hero_hw3d_alloc a = { uint32_t(pitch * height * bpp), fb ? 1u : 0u, -1, 0 };
    if (ioctl(sPoolFd, HERO_HW3D_ALLOC, &a) < 0 && (!fb || (a.flags = 0, ioctl(sPoolFd, HERO_HW3D_ALLOC, &a) < 0)))
        return -errno;
    private_handle_t* hnd = new private_handle_t(a.fd, a.size, private_handle_t::PRIV_FLAGS_HW3D);
    hnd->gpu_offset = a.offset;
    int err = mapBuffer(reinterpret_cast<gralloc_module_t*>(dev->common.module), hnd);
    if (err) { close(a.fd); delete hnd; return err; }
    hnd->width = width; hnd->height = height; hnd->stride = pitch; hnd->format = format; hnd->usage = usage;
    *pHandle = hnd; *pStride = pitch;
    return 0;
}

struct gralloc_context_t {
    alloc_device_t  device;
    /* our private data here */
};

static int gralloc_alloc_buffer(alloc_device_t* dev,
        size_t size, int usage, buffer_handle_t* pHandle);

/*****************************************************************************/

int fb_device_open(const hw_module_t* module, const char* name,
        hw_device_t** device);

static int gralloc_device_open(const hw_module_t* module, const char* name,
        hw_device_t** device);

extern int gralloc_lock(gralloc_module_t const* module,
        buffer_handle_t handle, int usage,
        int l, int t, int w, int h,
        void** vaddr);

extern int gralloc_unlock(gralloc_module_t const* module, 
        buffer_handle_t handle);

extern int gralloc_register_buffer(gralloc_module_t const* module,
        buffer_handle_t handle);

extern int gralloc_unregister_buffer(gralloc_module_t const* module,
        buffer_handle_t handle);

/*****************************************************************************/

static struct hw_module_methods_t gralloc_module_methods = {
        .open = gralloc_device_open
};

struct private_module_t HAL_MODULE_INFO_SYM = {
    .base = {
        .common = {
            .tag = HARDWARE_MODULE_TAG,
            .version_major = 1,
            .version_minor = 0,
            .id = GRALLOC_HARDWARE_MODULE_ID,
            .name = "gralloc.herohw3d (KMS framebuffer, msm_hw3d pool)",
            .author = "The Android Open Source Project; hero-art",
            .methods = &gralloc_module_methods
        },
        .registerBuffer = gralloc_register_buffer,
        .unregisterBuffer = gralloc_unregister_buffer,
        .lock = gralloc_lock,
        .unlock = gralloc_unlock,
    },
    .framebuffer = 0,
    .flags = 0,
    .numBuffers = 0,
    .bufferMask = 0,
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .currentBuffer = 0,
};

/*****************************************************************************/

static int gralloc_alloc_framebuffer_locked(alloc_device_t* dev,
        size_t size, int usage, buffer_handle_t* pHandle)
{
    private_module_t* m = reinterpret_cast<private_module_t*>(
            dev->common.module);

    // allocate the framebuffer
    if (m->framebuffer == NULL) {
        // initialize the framebuffer, the framebuffer is mapped once
        // and forever.
        int err = mapFrameBufferLocked(m);
        if (err < 0) {
            return err;
        }
    }

    const uint32_t bufferMask = m->bufferMask;
    const uint32_t numBuffers = m->numBuffers;
    const size_t bufferSize = m->finfo.line_length * m->info.yres;
    if (numBuffers == 1) {
        // If we have only one buffer, we never use page-flipping. Instead,
        // we return a regular buffer which will be memcpy'ed to the main
        // screen when post is called.
        int newUsage = (usage & ~GRALLOC_USAGE_HW_FB) | GRALLOC_USAGE_HW_2D;
        return gralloc_alloc_buffer(dev, bufferSize, newUsage, pHandle);
    }

    if (bufferMask >= ((1LU<<numBuffers)-1)) {
        // We ran out of buffers.
        return -ENOMEM;
    }

    // create a "fake" handles for it
    intptr_t vaddr = intptr_t(m->framebuffer->base);
    private_handle_t* hnd = new private_handle_t(dup(m->framebuffer->fd), size,
            private_handle_t::PRIV_FLAGS_FRAMEBUFFER);

    // find a free slot
    for (uint32_t i=0 ; i<numBuffers ; i++) {
        if ((bufferMask & (1LU<<i)) == 0) {
            m->bufferMask |= (1LU<<i);
            break;
        }
        vaddr += bufferSize;
    }
    
    hnd->base = vaddr;
    hnd->offset = vaddr - intptr_t(m->framebuffer->base);
    *pHandle = hnd;

    return 0;
}

static int gralloc_alloc_framebuffer(alloc_device_t* dev,
        size_t size, int usage, buffer_handle_t* pHandle)
{
    private_module_t* m = reinterpret_cast<private_module_t*>(
            dev->common.module);
    pthread_mutex_lock(&m->lock);
    int err = gralloc_alloc_framebuffer_locked(dev, size, usage, pHandle);
    pthread_mutex_unlock(&m->lock);
    return err;
}

static int gralloc_alloc_buffer(alloc_device_t* dev,
        size_t size, int /*usage*/, buffer_handle_t* pHandle)
{
    int err = 0;
    int fd = -1;

    size = roundUpToPageSize(size);
    
    fd = ashmem_create_region("gralloc-buffer", size);
    if (fd < 0) {
        ALOGE("couldn't create ashmem (%s)", strerror(-errno));
        err = -errno;
    }

    if (err == 0) {
        private_handle_t* hnd = new private_handle_t(fd, size, 0);
        gralloc_module_t* module = reinterpret_cast<gralloc_module_t*>(
                dev->common.module);
        err = mapBuffer(module, hnd);
        if (err == 0) {
            *pHandle = hnd;
        }
    }
    
    ALOGE_IF(err, "gralloc failed err=%s", strerror(-err));
    
    return err;
}

/*****************************************************************************/

inline size_t align(size_t value, size_t alignment)
{
    return ((value + alignment - 1) / alignment) * alignment;
}

static int gralloc_alloc(alloc_device_t* dev,
        int width, int height, int format, int usage,
        buffer_handle_t* pHandle, int* pStride)
{
    if (!pHandle || !pStride)
        return -EINVAL;

    int bytesPerPixel = 0;
    switch (format) {
        case HAL_PIXEL_FORMAT_RGBA_8888:
        case HAL_PIXEL_FORMAT_RGBX_8888:
        case HAL_PIXEL_FORMAT_BGRA_8888:
            bytesPerPixel = 4;
            break;
        case HAL_PIXEL_FORMAT_RGB_888:
            bytesPerPixel = 3;
            break;
        case HAL_PIXEL_FORMAT_RGB_565:
        case HAL_PIXEL_FORMAT_RAW16:
            bytesPerPixel = 2;
            break;
        default:
            return -EINVAL;
    }

    const size_t tileWidth = 2;
    const size_t tileHeight = 2;

    size_t stride = align(width, tileWidth);
    size_t size = align(height, tileHeight) * stride * bytesPerPixel + 4;

    int err;
    if (gralloc_alloc_pool(dev, width, height, format, usage, bytesPerPixel, pHandle, pStride) == 0)
        return 0;
    if (usage & GRALLOC_USAGE_HW_FB) {
        // HWC 1.1's client target defaults to RGBA_8888 even on our RGB565
        // display. Such targets must be ordinary buffers; HWC converts them.
        private_module_t* m = reinterpret_cast<private_module_t*>(dev->common.module);
        pthread_mutex_lock(&m->lock);
        err = mapFrameBufferLocked(m);
        pthread_mutex_unlock(&m->lock);
        if (err < 0) return err;
        if (format == HAL_PIXEL_FORMAT_RGB_565 && width == int(m->info.xres) &&
            height == int(m->info.yres))
            err = gralloc_alloc_framebuffer(dev, size, usage, pHandle);
        else
            err = gralloc_alloc_buffer(dev, size, usage & ~GRALLOC_USAGE_HW_FB, pHandle);
    } else {
        err = gralloc_alloc_buffer(dev, size, usage, pHandle);
    }

    if (err < 0) {
        return err;
    }

    private_handle_t* hnd = const_cast<private_handle_t*>(
            static_cast<const private_handle_t*>(*pHandle));
    if (hnd->flags & private_handle_t::PRIV_FLAGS_FRAMEBUFFER) {
        private_module_t* m = reinterpret_cast<private_module_t*>(dev->common.module);
        stride = m->finfo.line_length / bytesPerPixel;
    }
    hnd->width = width; hnd->height = height; hnd->stride = stride;
    hnd->format = format; hnd->usage = usage;
    *pStride = stride;
    return 0;
}

static int gralloc_free(alloc_device_t* dev,
        buffer_handle_t handle)
{
    if (private_handle_t::validate(handle) < 0)
        return -EINVAL;

    private_handle_t const* hnd = reinterpret_cast<private_handle_t const*>(handle);
    if (hnd->flags & private_handle_t::PRIV_FLAGS_FRAMEBUFFER) {
        // free this buffer
        private_module_t* m = reinterpret_cast<private_module_t*>(
                dev->common.module);
        const size_t bufferSize = m->finfo.line_length * m->info.yres;
        int index = (hnd->base - m->framebuffer->base) / bufferSize;
        m->bufferMask &= ~(1<<index); 
    } else { 
        gralloc_module_t* module = reinterpret_cast<gralloc_module_t*>(
                dev->common.module);
        terminateBuffer(module, const_cast<private_handle_t*>(hnd));
    }

    close(hnd->fd);
    delete hnd;
    return 0;
}

/*****************************************************************************/

static int gralloc_close(struct hw_device_t *dev)
{
    gralloc_context_t* ctx = reinterpret_cast<gralloc_context_t*>(dev);
    if (ctx) {
        /* TODO: keep a list of all buffer_handle_t created, and free them
         * all here.
         */
        free(ctx);
    }
    return 0;
}

int gralloc_device_open(const hw_module_t* module, const char* name,
        hw_device_t** device)
{
    int status = -EINVAL;
    if (!strcmp(name, GRALLOC_HARDWARE_GPU0)) {
        gralloc_context_t *dev;
        dev = (gralloc_context_t*)malloc(sizeof(*dev));

        /* initialize our state here */
        memset(dev, 0, sizeof(*dev));

        /* initialize the procs */
        dev->device.common.tag = HARDWARE_DEVICE_TAG;
        dev->device.common.version = 0;
        dev->device.common.module = const_cast<hw_module_t*>(module);
        dev->device.common.close = gralloc_close;

        dev->device.alloc   = gralloc_alloc;
        dev->device.free    = gralloc_free;

        *device = &dev->device.common;
        status = 0;
    } else {
        status = fb_device_open(module, name, device);
    }
    return status;
}
