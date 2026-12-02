#define LOG_TAG "HeroGpu"
#include "gpu.h"
#include <algorithm>
#include <dlfcn.h>
#include <string.h>
#include <log/log.h>

extern "C" void android_set_application_target_sdk_version(uint32_t);
extern "C" uint32_t android_get_application_target_sdk_version();

static int pot(int n) { int v = 1; while (v < n) v *= 2; return v; }

HeroGpu::~HeroGpu() {
    if (display_ != EGL_NO_DISPLAY && eglMakeCurrent_) {
        end();
        if (context_ != EGL_NO_CONTEXT) eglDestroyContext_(display_, context_);
        if (surface_ != EGL_NO_SURFACE) eglDestroySurface_(display_, surface_);
        eglTerminate_(display_);
    }
    if (lib_) dlclose(lib_);
}

bool HeroGpu::init(const char* library, int width, int height) {
    if (lib_ || width <= 0 || height <= 0) return false;
    // Only the private dlopen needs Eclair's text-relocation policy. Restore it immediately.
    const uint32_t sdk = android_get_application_target_sdk_version();
    android_set_application_target_sdk_version(22);
    lib_ = dlopen(library, RTLD_NOW | RTLD_LOCAL);
    android_set_application_target_sdk_version(sdk);
    if (!lib_) { ALOGE("HeroGpu dlopen: %s", dlerror()); return false; }
#define LOAD(name) name##_ = reinterpret_cast<decltype(name##_)>(dlsym(lib_, #name)); \
    if (!name##_) { ALOGE("HeroGpu missing %s", #name); return false; }
    HERO_EGL_FUNCS(LOAD)
    HERO_GL_FUNCS(LOAD)
#undef LOAD
    width_ = width; height_ = height;
    display_ = eglGetDisplay_(EGL_DEFAULT_DISPLAY);
    if (display_ == EGL_NO_DISPLAY || !eglInitialize_(display_, nullptr, nullptr)) { ALOGE("HeroGpu eglInitialize failed"); return false; }
    const EGLint ca[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 5,
        EGL_GREEN_SIZE, 6, EGL_BLUE_SIZE, 5, EGL_ALPHA_SIZE, 0, EGL_NONE };
    EGLConfig config; EGLint count = 0;
    if (!eglChooseConfig_(display_, ca, &config, 1, &count) || !count) { ALOGE("HeroGpu chooseConfig failed"); return false; }
    const EGLint sa[] = { EGL_WIDTH, width, EGL_HEIGHT, height, EGL_NONE };
    surface_ = eglCreatePbufferSurface_(display_, config, sa);
    context_ = eglCreateContext_(display_, config, EGL_NO_CONTEXT, nullptr);
    if (surface_ == EGL_NO_SURFACE || context_ == EGL_NO_CONTEXT || !begin()) { ALOGE("HeroGpu create/bind failed surface=%p context=%p", surface_, context_); return false; }
    width_ = width; height_ = height;
    glGetIntegerv_(GL_MAX_TEXTURE_SIZE, &maxTexture_);
    ALOGI("HeroGpu %dx%d: %s; max texture %d", width, height, glGetString_(GL_RENDERER), maxTexture_);
    readback_.resize(width * height * 4);
    end();
    return maxTexture_ > 0;
}

bool HeroGpu::begin() {
    if (context_ == EGL_NO_CONTEXT || surface_ == EGL_NO_SURFACE) return false;
    if (!eglMakeCurrent_(display_, surface_, surface_, context_)) { ALOGE("HeroGpu makeCurrent failed"); return false; }
    current_ = true;
    // Drain prior errors, including an unsupported read format queried by a driver.
    while (glGetError_() != GL_NO_ERROR) {}
    glViewport_(0, 0, width_, height_);
    glMatrixMode_(GL_PROJECTION); glLoadIdentity_();
    if (width_ && height_) glOrthof_(0, width_, height_, 0, -1, 1);
    glMatrixMode_(GL_MODELVIEW); glLoadIdentity_();
    glDisable_(GL_SCISSOR_TEST); glDisable_(GL_BLEND); glDisable_(GL_DITHER);
    glClearColor_(0, 0, 0, 1); glClear_(GL_COLOR_BUFFER_BIT);
    glEnable_(GL_TEXTURE_2D);
    glEnableClientState_(GL_VERTEX_ARRAY); glEnableClientState_(GL_TEXTURE_COORD_ARRAY);
    glTexEnvx_(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    GLenum error = glGetError_();
    if (error) ALOGE("HeroGpu begin GL error %x", error);
    return error == GL_NO_ERROR;
}

bool HeroGpu::draw(size_t slot, const void* pixels, int width, int height, int stride,
                   int format, const hwc_layer_1_t& layer) {
    if (!current_ || !pixels || width <= 0 || height <= 0 || stride < width ||
        pot(width) > maxTexture_ || pot(height) > maxTexture_) return false;
    const bool rgb565 = format == HAL_PIXEL_FORMAT_RGB_565;
    if (!rgb565 && format != HAL_PIXEL_FORMAT_RGBA_8888 && format != HAL_PIXEL_FORMAT_RGBX_8888 &&
        format != HAL_PIXEL_FORMAT_BGRA_8888) return false;
    if (slot >= textures_.size()) textures_.resize(slot + 1);
    Texture& t = textures_[slot];
    if (!t.name) glGenTextures_(1, &t.name);
    glBindTexture_(GL_TEXTURE_2D, t.name);
    const GLenum glformat = rgb565 ? GL_RGB : GL_RGBA;
    const GLenum type = rgb565 ? GL_UNSIGNED_SHORT_5_6_5 : GL_UNSIGNED_BYTE;
    const int tw = pot(width), th = pot(height), bpp = rgb565 ? 2 : 4;
    glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei_(GL_UNPACK_ALIGNMENT, 1);
    if (t.width != tw || t.height != th || t.format != format) {
        glTexImage2D_(GL_TEXTURE_2D, 0, glformat, tw, th, 0, glformat, type, nullptr);
        t.width = tw; t.height = th; t.format = format;
    }
    // ES 1 has no UNPACK_ROW_LENGTH. Pack rows, and normalize X/BGRA to RGBA.
    scratch_.resize(width * height * bpp);
    const uint8_t* src = static_cast<const uint8_t*>(pixels);
    for (int y = 0; y < height; ++y) {
        uint8_t* dst = scratch_.data() + y * width * bpp;
        memcpy(dst, src + y * stride * bpp, width * bpp);
        if (format == HAL_PIXEL_FORMAT_RGBX_8888)
            for (int x = 0; x < width; ++x) dst[x * 4 + 3] = 255;
        if (format == HAL_PIXEL_FORMAT_BGRA_8888)
            for (int x = 0; x < width; ++x) std::swap(dst[x * 4], dst[x * 4 + 2]);
    }
    glTexSubImage2D_(GL_TEXTURE_2D, 0, 0, 0, width, height, glformat, type, scratch_.data());
    const hwc_rect_t& r = layer.displayFrame;
    const hwc_rect_t& c = layer.sourceCrop;
    const GLfloat vertices[] = { float(r.left), float(r.top), float(r.right), float(r.top),
        float(r.left), float(r.bottom), float(r.right), float(r.bottom) };
    GLfloat uv[8];
    for (int i = 0; i < 4; ++i) {
        float x = i & 1, y = i >> 1;
        if (layer.transform & HWC_TRANSFORM_ROT_90) { float old = x; x = y; y = 1 - old; }
        if (layer.transform & HWC_TRANSFORM_FLIP_H) x = 1 - x;
        if (layer.transform & HWC_TRANSFORM_FLIP_V) y = 1 - y;
        uv[2*i] = (c.left + x * (c.right - c.left)) / tw;
        uv[2*i+1] = (c.top + y * (c.bottom - c.top)) / th;
    }
    // HWC 1.1 has no planeAlpha contract (introduced in 1.2).
    glColor4f_(1, 1, 1, 1);
    if (layer.blending == HWC_BLENDING_NONE) glDisable_(GL_BLEND);
    else {
        glEnable_(GL_BLEND);
        glBlendFunc_(layer.blending == HWC_BLENDING_PREMULT ? GL_ONE : GL_SRC_ALPHA,
                     GL_ONE_MINUS_SRC_ALPHA);
    }
    glVertexPointer_(2, GL_FLOAT, 0, vertices); glTexCoordPointer_(2, GL_FLOAT, 0, uv);
    glEnable_(GL_SCISSOR_TEST);
    // Visible region rects are non-overlapping; obey them to avoid drawing hidden content.
    for (size_t i = 0; i < layer.visibleRegionScreen.numRects; ++i) {
        const hwc_rect_t& clip = layer.visibleRegionScreen.rects[i];
        int left = std::max(0, std::max(r.left, clip.left));
        int top = std::max(0, std::max(r.top, clip.top));
        int right = std::min(width_, std::min(r.right, clip.right));
        int bottom = std::min(height_, std::min(r.bottom, clip.bottom));
        if (right <= left || bottom <= top) continue;
        glScissor_(left, height_ - bottom, right - left, bottom - top);
        glDrawArrays_(GL_TRIANGLE_STRIP, 0, 4);
    }
    return glGetError_() == GL_NO_ERROR;
}

bool HeroGpu::readback(uint16_t* pixels, int stride) {
    if (!current_ || !pixels || stride < width_) return false;
    glDisable_(GL_SCISSOR_TEST);
    glPixelStorei_(GL_PACK_ALIGNMENT, 1);
    // RGBA/UNSIGNED_BYTE is mandatory in GLES 1, unlike RGB/565 reads.
    glReadPixels_(0, 0, width_, height_, GL_RGBA, GL_UNSIGNED_BYTE, readback_.data());
    glFinish_();
    if (glGetError_() != GL_NO_ERROR) return false;
    for (int y = 0; y < height_; ++y) {
        const uint8_t* row = readback_.data() + (height_ - 1 - y) * width_ * 4;
        for (int x = 0; x < width_; ++x)
            pixels[y * stride + x] = ((row[x*4] >> 3) << 11) | ((row[x*4+1] >> 2) << 5) | (row[x*4+2] >> 3);
    }
    return true;
}

void HeroGpu::end() {
    if (current_) eglMakeCurrent_(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    current_ = false;
}
