#define LOG_TAG "HeroHwc"
#include "gpu3d.h"
#include <dlfcn.h>
#include <log/log.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

extern "C" void android_set_application_target_sdk_version(uint32_t);
extern "C" uint32_t android_get_application_target_sdk_version();

#define GL_DIRECT_TEXTURE_2D_QUALCOMM 0x7E80

namespace {
#define EGL_FUNCS(X) X(eglGetDisplay) X(eglInitialize) X(eglChooseConfig) X(eglCreateContext) X(eglMakeCurrent) \
    X(eglSwapBuffers) X(eglGetError)
#define GL_FUNCS(X) X(glGetString) X(glGetError) X(glViewport) X(glMatrixMode) X(glLoadIdentity) X(glOrthof) \
    X(glClearColor) X(glClear) X(glEnable) X(glDisable) X(glEnableClientState) X(glVertexPointer) \
    X(glTexCoordPointer) X(glBlendFunc) X(glGenTextures) X(glBindTexture) X(glTexParameteri) X(glTexImage2D) \
    X(glDrawArrays) X(glTexEnvx) X(glColor4f) X(glColor4x)
#define DECL(n) decltype(&::n) p_##n;
EGL_FUNCS(DECL) GL_FUNCS(DECL)
#undef DECL
EGLSurface (*p_createWindow)(EGLDisplay, EGLConfig, void*, const EGLint*);

double now() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

// the window: frames go to the targets in turn; the library calls swapBuffers after the GPU interrupt
// and reads `offset` again for the next frame
struct Ring { uint32_t offs[4]; int n, cur; };
Ring ring;
void nop(egl_native_window_t*) {}
void nopRect(egl_native_window_t*, int, int, int, int) {}
uint32_t nextBuf(egl_native_window_t*) { return 0; }
uint32_t swapCb(egl_native_window_t* w) { ring.cur = (ring.cur + 1) % ring.n; w->offset = ring.offs[ring.cur]; return 0; }
} // namespace

bool Gpu3d::init(const char* library, int width, int height, uint32_t reserve, const char** why) {
    *why = "";
    const uint32_t sdk = android_get_application_target_sdk_version();
    android_set_application_target_sdk_version(22);   // the library has text relocations (D42)
    void* lib = dlopen(library, RTLD_NOW | RTLD_LOCAL);
    android_set_application_target_sdk_version(sdk);
    if (!lib) { ALOGE("dlopen %s: %s", library, dlerror()); *why = "dlopen"; return false; }
#define LOAD(n) p_##n = reinterpret_cast<decltype(p_##n)>(dlsym(lib, #n)); if (!p_##n) { *why = #n; return false; }
    EGL_FUNCS(LOAD) GL_FUNCS(LOAD)
#undef LOAD
    p_createWindow = reinterpret_cast<decltype(p_createWindow)>(dlsym(lib, "__qcom_eglCreateWindowSurface"));
    void** cfg = static_cast<void**>(dlsym(lib, "GraphicsOEMConfig"));
    if (!p_createWindow || !cfg) { *why = "library entry points"; return false; }
    width_ = width; height_ = height;
    dpy_ = p_eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy_ == EGL_NO_DISPLAY || !p_eglInitialize(dpy_, nullptr, nullptr)) { *why = "eglInitialize"; return false; }
    // the library's EBI reserve (oem_init stores it at GraphicsOEMConfig+48) must cover the kernel pool:
    // its own arena starts there, and the GPU would otherwise overwrite gralloc buffers
    const uint32_t libReserve = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(*cfg) + 48);
    // and its SMI reserve (+68) the SMI part of the pool (msm_hw3d.pool_smi_kb)
    uint32_t smiPool = 0;
    if (FILE* f = fopen("/sys/module/msm_hw3d/parameters/pool_smi_kb", "r")) {
        unsigned kb = 0; if (fscanf(f, "%u", &kb) == 1) smiPool = kb << 10; fclose(f); }
    const uint32_t libSmi = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(*cfg) + 68);
    if (libSmi < smiPool) {
        ALOGE("library reserves %#x of SMI, the pool needs %#x: wrong runtime copy", libSmi, smiPool);
        *why = "library SMI reserve smaller than the pool"; return false;
    }
    if (libReserve < reserve) {
        ALOGE("library reserves %#x of EBI, the pool needs %#x: wrong runtime copy", libReserve, reserve);
        *why = "library reserve smaller than the pool"; return false;
    }
    const EGLint ca[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 5, EGL_GREEN_SIZE, 6, EGL_BLUE_SIZE, 5,
                          EGL_ALPHA_SIZE, 0, EGL_DEPTH_SIZE, 0, EGL_NONE };
    EGLint n = 0;
    if (!p_eglChooseConfig(dpy_, ca, &cfg_, 1, &n) || !n) { *why = "no RGB565 window config"; return false; }
    ctx_ = p_eglCreateContext(dpy_, cfg_, EGL_NO_CONTEXT, nullptr);
    if (ctx_ == EGL_NO_CONTEXT) { *why = "eglCreateContext"; return false; }
    ALOGI("library %s: EBI reserve %#x (pool %#x)", library, libReserve, reserve);
    return true;
}

// the window is created on the first frame, once the targets are known
bool Gpu3d::begin(uint32_t target, int pitch) {
    t0_ = now();
    if (surf_ == EGL_NO_SURFACE) {
        if (!ring.n) return false;
        memset(&win_, 0, sizeof win_);
        win_.magic = 0x600913; win_.version = sizeof win_;
        win_.width = width_; win_.height = height_; win_.stride = pitch;
        win_.format = 4;   // PIXEL_FORMAT_RGB_565
        win_.offset = ring.offs[ring.cur]; win_.xdpi = win_.ydpi = 160; win_.fps = 60; win_.fd = -1;
        win_.memory_type = 1;   // NATIVE_MEMORY_TYPE_GPU
        win_.incRef = nop; win_.decRef = nop; win_.swapBuffers = swapCb; win_.setSwapRectangle = nopRect;
        win_.nextBuffer = nextBuf; win_.connect = nop; win_.disconnect = nop;
        surf_ = p_createWindow(dpy_, cfg_, &win_, nullptr);
        if (surf_ == EGL_NO_SURFACE || !p_eglMakeCurrent(dpy_, surf_, surf_, ctx_)) {
            ALOGE("window surface: %#x", p_eglGetError()); surf_ = EGL_NO_SURFACE; return false;
        }
        strncpy(renderer, reinterpret_cast<const char*>(p_glGetString(GL_RENDERER)), sizeof renderer - 1);
        p_glGenTextures(16, tex_);
        p_glViewport(0, 0, width_, height_);
        p_glMatrixMode(GL_PROJECTION); p_glLoadIdentity();
        p_glOrthof(0, width_, height_, 0, -1, 1);   // screen pixels, y down: buffer row 0 at the top
        p_glMatrixMode(GL_MODELVIEW); p_glLoadIdentity();
        p_glDisable(GL_DITHER); p_glDisable(GL_DEPTH_TEST);
        p_glEnable(GL_TEXTURE_2D);
        p_glEnableClientState(GL_VERTEX_ARRAY); p_glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        ready_ = true;
    }
    if (win_.offset != intptr_t(target)) { ALOGE("target %#x, window at %#x", target, unsigned(win_.offset)); return false; }
    while (p_glGetError() != GL_NO_ERROR) {}
    return true;
}

void Gpu3dSetTargets(const uint32_t* offs, int n) {
    ring.n = n > 4 ? 4 : n; ring.cur = 0;
    for (int i = 0; i < ring.n; i++) ring.offs[i] = offs[i];
}
int Gpu3dCurrentTarget() { return ring.cur; }

bool Gpu3d::clear() {
    p_glDisable(GL_BLEND);
    p_glClearColor(0, 0, 0, 1);
    p_glClear(GL_COLOR_BUFFER_BIT);
    return true;
}

bool Gpu3d::draw(const Gpu3dLayer& l) {
    const bool rgb = l.format == HAL_PIXEL_FORMAT_RGB_565;
    p_glBindTexture(GL_TEXTURE_2D, tex_[nextTex_]); nextTex_ = (nextTex_ + 1) % 16;
    const bool scaled = (l.x1 - l.x0) != ((l.transform & HWC_TRANSFORM_ROT_90) ? l.v1 - l.v0 : l.u1 - l.u0) ||
                        (l.y1 - l.y0) != ((l.transform & HWC_TRANSFORM_ROT_90) ? l.u1 - l.u0 : l.v1 - l.v0);
    const GLint filter = scaled ? GL_LINEAR : GL_NEAREST;
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    // the texture is the buffer itself (GPU address offset + 0x100000); re-specified every frame so the
    // library invalidates its texture state for the new contents. Never glDeleteTextures a direct texture:
    // the library then unlinks it from a texture-memory list it was never on (s13h-k2: SIGSEGV in
    // texturePriorityListRemove)
    if (rgb) p_glTexImage2D(GL_DIRECT_TEXTURE_2D_QUALCOMM, 0, GL_RGB, l.pitch, l.rows, 0, GL_RGB,
                            GL_UNSIGNED_SHORT_5_6_5, reinterpret_cast<void*>(uintptr_t(l.offset)));
    else p_glTexImage2D(GL_DIRECT_TEXTURE_2D_QUALCOMM, 0, GL_RGBA, l.pitch, l.rows, 0, GL_RGBA,
                        GL_UNSIGNED_BYTE, reinterpret_cast<void*>(uintptr_t(l.offset)));
    const float a = l.alpha / 255.f;
    if (l.blending == HWC_BLENDING_NONE && l.alpha == 255) {
        p_glDisable(GL_BLEND);
        p_glTexEnvx(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    } else {
        p_glEnable(GL_BLEND);
        p_glTexEnvx(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        if (l.blending == HWC_BLENDING_COVERAGE) { p_glColor4f(1, 1, 1, a); p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); }
        else { p_glColor4f(a, a, a, a); p_glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA); }
    }
    const GLfloat v[] = { l.x0, l.y0, l.x1, l.y0, l.x0, l.y1, l.x1, l.y1 };
    // the GPU normalizes t to the power-of-two height (s13h-k2 probe: a 300-row direct texture was sampled
    // 512/300 rows per output row with t = row / 300)
    int potRows = 1; while (potRows < l.rows) potRows <<= 1;
    GLfloat uv[8];
    for (int i = 0; i < 4; ++i) {   // corner i: x = i & 1, y = i >> 1 (as hwcomposer-herogpu, pixel-tested)
        float x = i & 1, y = i >> 1;
        if (l.transform & HWC_TRANSFORM_ROT_90) { float o = x; x = y; y = 1 - o; }
        if (l.transform & HWC_TRANSFORM_FLIP_H) x = 1 - x;
        if (l.transform & HWC_TRANSFORM_FLIP_V) y = 1 - y;
        uv[2 * i] = (l.u0 + x * (l.u1 - l.u0)) / l.pitch;
        uv[2 * i + 1] = (l.v0 + y * (l.v1 - l.v0)) / potRows;
    }
    p_glVertexPointer(2, GL_FLOAT, 0, v); p_glTexCoordPointer(2, GL_FLOAT, 0, uv);
    p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    GLenum e = p_glGetError();
    if (e) ALOGE("draw: GL error %#x (offset %#x %dx%d format %d)", e, l.offset, l.pitch, l.rows, l.format);
    return e == GL_NO_ERROR;
}

bool Gpu3d::finish() {
    const bool ok = p_eglSwapBuffers(dpy_, surf_);
    lastMs_ = now() - t0_;
    if (!ok) ALOGE("eglSwapBuffers: %#x", p_eglGetError());
    return ok;
}
