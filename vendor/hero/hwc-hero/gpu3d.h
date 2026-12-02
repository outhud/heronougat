// Zero-copy GPU composition on the 2010 Adreno 130 library (hero-art stage 13h, HWC.md). Layers are sampled in
// place with GL_QUALCOMM_direct_texture from the msm_hw3d gralloc pool; the frame is rendered through a cupcake
// egl_native_window_t straight into a pool buffer that hero_mddi scans out. No uploads, no readback.
#pragma once
#include <EGL/egl.h>
#include <GLES/gl.h>
#include <hardware/hwcomposer.h>
#include <stdint.h>

// cupcake <GLES/eglnatives.h>, 188 bytes: the library checks magic, version and memory_type
struct egl_native_window_t {
    uint32_t magic, version, ident;
    int width, height, stride, format;
    intptr_t offset;
    uint32_t flags;
    float xdpi, ydpi, fps;
    intptr_t base;
    int fd;
    uint8_t memory_type, reserved_pad[3];
    int reserved[8];
    int vstride;
    void (*incRef)(egl_native_window_t*);
    void (*decRef)(egl_native_window_t*);
    uint32_t (*swapBuffers)(egl_native_window_t*);
    void (*setSwapRectangle)(egl_native_window_t*, int, int, int, int);
    void (*reserved_proc_0)(void);
    uint32_t (*nextBuffer)(egl_native_window_t*);
    void (*connect)(egl_native_window_t*);
    void (*disconnect)(egl_native_window_t*);
    void (*reserved_proc[11])(void);
    intptr_t oem[4];
};
static_assert(sizeof(egl_native_window_t) == 188, "egl_native_window_t layout");

struct Gpu3dLayer {
    uint32_t offset;          // EBI offset of the buffer
    int pitch, rows, format;  // pitch in pixels (power of two), HAL format
    float u0, v0, u1, v1;     // source crop in texels
    float x0, y0, x1, y1;     // destination in screen pixels (y down)
    uint32_t transform;       // HWC_TRANSFORM_*
    int blending;             // HWC_BLENDING_*
    uint8_t alpha;            // plane alpha
};

// the scanout buffers the window renders into, in turn (EBI offsets); set before the first begin()
void Gpu3dSetTargets(const uint32_t* offs, int n);
int Gpu3dCurrentTarget();

class Gpu3d {
public:
    // library: private runtime copy (patch-blob.py uid direct565 reserve=POOL); reserve: EBI bytes the
    // kernel pool owns, which must not exceed the library's own reserve (GraphicsOEMConfig+48)
    bool init(const char* library, int width, int height, uint32_t reserve, const char** why);
    // starts a frame rendered into the buffer at EBI offset `target` (pitch in pixels, RGB565)
    bool begin(uint32_t target, int pitch);
    bool draw(const Gpu3dLayer& l);
    bool clear();
    // submits and waits for the GPU (interrupt); false on a GL/EGL error
    bool finish();
    double lastMs() const { return lastMs_; }
    bool ok() const { return ready_; }
    char renderer[64] = "";
private:
    bool ready_ = false;
    int width_ = 0, height_ = 0;
    double t0_ = 0, lastMs_ = 0;
    EGLDisplay dpy_ = EGL_NO_DISPLAY;
    EGLContext ctx_ = EGL_NO_CONTEXT;
    EGLSurface surf_ = EGL_NO_SURFACE;
    EGLConfig cfg_ = nullptr;
    egl_native_window_t win_ = {};
    GLuint tex_[16] = {};
    int nextTex_ = 0;
};
