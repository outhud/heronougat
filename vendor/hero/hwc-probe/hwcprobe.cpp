// hwcprobe LIB [MODE] : zero-copy feasibility probe for the 2010 Adreno 130 blob (hero-art stage 13h, HWC.md).
// Runs as root in one process, owns the GPU for its lifetime (msm_hw3d is single-client) and touches only
// the hw3d EBI region's gralloc reserve (the first GraphicsOEMConfig+48 bytes, 0x12c000 stock), which the
// blob never allocates from. Modes (default all):
//   info   : EGL/GL strings, configs, the hw3d mappings and regions, which 64 KB chunks of EBI/SMI the blob uses
//   direct : GL_QUALCOMM_direct_texture from the reserve: RGBA8888 and RGB565, POT and NPOT heights,
//            pitch 512 for a 320-wide layer; drawn 1:1 into a pbuffer, read back, compared
//   window : a cupcake egl_native_window_t (memory_type GPU) whose offset points into the reserve; the
//            frame rendered there is read by the CPU from the EBI mapping and compared
//   perf   : full-screen composition into a double-buffered 320x480 RGB565 window in the reserve:
//            A = one opaque RGB565 layer (pitch 512), B = A + a blended 320x24 RGBA bar,
//            C = A + a blended full-screen RGBA layer (needs a >= 2.4 MB reserve); wall and process CPU
//            per frame, swap (IRQ wait) vs glFinish
// Prints one "RESULT ..." line per check. Never writes outside the reserve; exits on the first GL error
// in a check that addresses memory.
#include <EGL/egl.h>
#include <GLES/gl.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

extern "C" void android_set_application_target_sdk_version(uint32_t);
extern "C" uint32_t android_get_application_target_sdk_version();

#define GL_DIRECT_TEXTURE_2D_QUALCOMM 0x7E80
#define GPU_BASE 0x100000u   // GPU address of EBI offset 0 (AsicGetProperty)

// cupcake <GLES/eglnatives.h>, 188 bytes; the blob checks magic, version and memory_type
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

struct hw3d_region { unsigned long phys, map_offset, len; };
#define HW3D_GET_REGIONS _IOR('h', 0x82, struct hw3d_region*)

#define EGL_FUNCS(X) X(eglGetDisplay) X(eglInitialize) X(eglChooseConfig) X(eglGetConfigs) \
    X(eglGetConfigAttrib) X(eglCreatePbufferSurface) X(eglCreateContext) X(eglMakeCurrent) \
    X(eglDestroySurface) X(eglGetError) X(eglQueryString) X(eglSwapBuffers)
#define GL_FUNCS(X) X(glGetString) X(glGetError) X(glViewport) X(glMatrixMode) X(glLoadIdentity) \
    X(glOrthof) X(glClearColor) X(glClear) X(glEnable) X(glDisable) X(glEnableClientState) \
    X(glVertexPointer) X(glTexCoordPointer) X(glBlendFunc) X(glGenTextures) X(glBindTexture) \
    X(glTexParameteri) X(glTexImage2D) X(glDrawArrays) X(glFinish) X(glReadPixels) X(glTexEnvx) \
    X(glColor4f) X(glPixelStorei) X(glDeleteTextures)
#define DECL(n) static decltype(&::n) p_##n;
EGL_FUNCS(DECL) GL_FUNCS(DECL)
#undef DECL
typedef EGLSurface (*CreateWin)(EGLDisplay, EGLConfig, void*, const EGLint*);
static CreateWin p_qcomCreateWindow;

static EGLDisplay dpy;
static EGLContext ctx;
static EGLConfig cfg565;
static uint8_t* ebi;         // CPU view of EBI (the blob's strongly-ordered mapping)
static uint8_t* smi;
static size_t ebiLen, smiLen, reserve = 0x12c000;
static unsigned long ebiPhys, smiPhys;
static int fails;

static double now(clockid_t c) { timespec t; clock_gettime(c, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static void result(const char* name, bool ok, const char* fmt = "", ...) __attribute__((format(printf, 3, 4)));
static void result(const char* name, bool ok, const char* fmt, ...) {
    char b[512]; va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
    printf("RESULT %s %s %s\n", name, ok ? "PASS" : "FAIL", b); fflush(stdout);
    if (!ok) fails++;
}
static GLenum glerr() { GLenum e = p_glGetError(), f; while ((f = p_glGetError()) != GL_NO_ERROR) {} return e; }

static bool load(const char* lib) {
    uint32_t sdk = android_get_application_target_sdk_version();
    android_set_application_target_sdk_version(22);   // the blob has text relocations (D42)
    void* h = dlopen(lib, RTLD_NOW | RTLD_LOCAL);
    android_set_application_target_sdk_version(sdk);
    if (!h) { printf("dlopen: %s\n", dlerror()); return false; }
#define LOAD(n) p_##n = (decltype(p_##n))dlsym(h, #n); if (!p_##n) { printf("missing %s\n", #n); return false; }
    EGL_FUNCS(LOAD) GL_FUNCS(LOAD)
#undef LOAD
    p_qcomCreateWindow = (CreateWin)dlsym(h, "__qcom_eglCreateWindowSurface");
    return p_qcomCreateWindow != nullptr;
}

// the blob's own hw3d mappings and fd (it opens /dev/msm_hw3dc in eglInitialize)
static bool findRegions() {
    FILE* f = fopen("/proc/self/maps", "r");
    char line[512];
    while (f && fgets(line, sizeof line, f)) {
        if (!strstr(line, "msm_hw3d")) continue;
        unsigned long a, b, off; char perm[8];
        if (sscanf(line, "%lx-%lx %7s %lx", &a, &b, perm, &off) != 4) continue;
        printf("map %s", line);
        if (off == 0) { ebi = (uint8_t*)a; }
        else if (off == 0x10000000) { smi = (uint8_t*)a; }
    }
    if (f) fclose(f);
    for (int fd = 3; fd < 256; fd++) {
        char p[64], t[128]; snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
        ssize_t n = readlink(p, t, sizeof t - 1); if (n <= 0) continue; t[n] = 0;
        if (!strstr(t, "msm_hw3dc")) continue;
        hw3d_region r[3];
        if (ioctl(fd, HW3D_GET_REGIONS, r) == 0) {
            ebiPhys = r[0].phys; ebiLen = r[0].len; smiPhys = r[1].phys; smiLen = r[1].len;
            printf("regions: ebi phys %#lx len %#lx, smi phys %#lx len %#lx, regs phys %#lx len %#lx\n",
                   r[0].phys, r[0].len, r[1].phys, r[1].len, r[2].phys, r[2].len);
        }
    }
    return ebi && ebiLen;
}

static void chunkMap(const char* name, const uint8_t* base, size_t len) {
    char m[160] = ""; size_t n = 0;
    for (size_t c = 0; c < len && n < sizeof m - 1; c += 0x10000) {
        const uint32_t* w = (const uint32_t*)(base + c); bool used = false;
        for (size_t i = 0; i < 0x10000 / 4; i += 7) if (w[i]) { used = true; break; }
        m[n++] = used ? '#' : '.';
    }
    m[n] = 0;
    printf("used 64K chunks %s: %s\n", name, m);
}

static void ortho(int w, int h) {
    p_glViewport(0, 0, w, h);
    p_glMatrixMode(GL_PROJECTION); p_glLoadIdentity(); p_glOrthof(0, w, 0, h, -1, 1);
    p_glMatrixMode(GL_MODELVIEW); p_glLoadIdentity();
    p_glDisable(GL_DITHER); p_glDisable(GL_BLEND);
    p_glEnableClientState(GL_VERTEX_ARRAY); p_glEnableClientState(GL_TEXTURE_COORD_ARRAY);
}
// quad x0,y0..x1,y1 (GL window coordinates, y up) sampling texels [0,tw)x[0,th) of a pitch x rows texture;
// texture row 0 (lowest address) at the top of the quad, as SurfaceFlinger draws a buffer
static void quad(float x0, float y0, float x1, float y1, int tw, int th, int pitch, int rows) {
    const GLfloat v[] = { x0, y0, x1, y0, x0, y1, x1, y1 };
    int prows = 1; while (prows < rows) prows <<= 1;   // the GPU normalizes t to the power-of-two height
    const float u = float(tw) / pitch, t = float(th) / prows;
    const GLfloat c[] = { 0, t, u, t, 0, 0, u, 0 };
    p_glVertexPointer(2, GL_FLOAT, 0, v); p_glTexCoordPointer(2, GL_FLOAT, 0, c);
    p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}
static GLuint directTex(uint32_t off, bool rgb565, int pitch, int rows, GLenum* err) {
    GLuint t; p_glGenTextures(1, &t); p_glBindTexture(GL_TEXTURE_2D, t);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glerr();
    if (rgb565) p_glTexImage2D(GL_DIRECT_TEXTURE_2D_QUALCOMM, 0, GL_RGB, pitch, rows, 0, GL_RGB,
                               GL_UNSIGNED_SHORT_5_6_5, (void*)(uintptr_t)off);
    else p_glTexImage2D(GL_DIRECT_TEXTURE_2D_QUALCOMM, 0, GL_RGBA, pitch, rows, 0, GL_RGBA,
                        GL_UNSIGNED_BYTE, (void*)(uintptr_t)off);
    *err = glerr();
    return t;
}

// patterns: distinct R and B so a swap shows; values exact in RGB565
static uint16_t pat565(int x, int y) { return uint16_t(((x * 7 + y) & 31) << 11 | ((y * 3 + x) & 63) << 5 | ((x ^ y) & 31)); }
static uint32_t pat8888(int x, int y, bool opaque) {   // bytes R,G,B,A in memory
    uint32_t r = ((x * 7 + y) & 31) << 3, g = ((y * 3 + x) & 63) << 2, b = ((x ^ y) & 31) << 3;
    uint32_t a = opaque ? 255 : ((x + y) & 1 ? 255 : 128);
    return r | g << 8 | b << 16 | a << 24;
}
static uint8_t* cpuAt(uint32_t off) { return off >= ebiLen ? smi + (off - ebiLen) : ebi + off; }
static void fill(uint32_t off, int pitch, int rows, bool rgb565, bool opaque) {
    uint8_t* base = cpuAt(off);
    for (int y = 0; y < rows; y++) {
        if (rgb565) { uint16_t* p = (uint16_t*)base + y * pitch; for (int x = 0; x < pitch; x++) p[x] = pat565(x, y); }
        else { uint32_t* p = (uint32_t*)base + y * pitch; for (int x = 0; x < pitch; x++) p[x] = pat8888(x, y, opaque); }
    }
}
static uint16_t to565(uint32_t rgba) { return uint16_t((rgba & 0xf8) << 8 | (rgba >> 5 & 0x7e0) | (rgba >> 19 & 0x1f)); }

static EGLSurface pbuffer(int w, int h) {
    const EGLint a[] = { EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE };
    EGLSurface s = p_eglCreatePbufferSurface(dpy, cfg565, a);
    if (s == EGL_NO_SURFACE || !p_eglMakeCurrent(dpy, s, s, ctx)) { printf("pbuffer %dx%d failed %#x\n", w, h, p_eglGetError()); return EGL_NO_SURFACE; }
    return s;
}

// draws texels [0,tw)x[0,th) 1:1 into a tw x th pbuffer, reads back RGBA, compares with the 565 pattern
static bool skipFill;
static void directCheck(const char* name, uint32_t off, bool rgb565, int tw, int th, int pitch) {
    if (!skipFill) fill(off, pitch, th, rgb565, true);
    EGLSurface s = pbuffer(tw, th); if (s == EGL_NO_SURFACE) { result(name, false, "no pbuffer"); return; }
    ortho(tw, th); p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
    p_glEnable(GL_TEXTURE_2D); p_glTexEnvx(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    GLenum e; GLuint t = directTex(off, rgb565, pitch, th, &e); (void)t;
    if (e) { result(name, false, "glTexImage2D(DIRECT) error %#x", e); p_eglDestroySurface(dpy, s); return; }
    quad(0, 0, tw, th, tw, th, pitch, th);
    uint32_t* rb = (uint32_t*)calloc(tw * th, 4);
    p_glReadPixels(0, 0, tw, th, GL_RGBA, GL_UNSIGNED_BYTE, rb);
    e = glerr();
    int bad = 0, swapped = 0, first = -1; uint16_t got0 = 0, want0 = 0;
    for (int y = 0; y < th; y++) for (int x = 0; x < tw; x++) {
        int sy = th - 1 - y;   // readback row 0 = bottom = texture's last row
        uint16_t want = rgb565 ? pat565(x, sy) : to565(pat8888(x, sy, true));
        uint16_t got = to565(rb[y * tw + x]);
        uint16_t gotSwap = uint16_t((got & 0x1f) << 11 | (got & 0x7e0) | got >> 11);
        if (got != want) { if (gotSwap == want) swapped++; if (first < 0) { first = sy * tw + x; got0 = got; want0 = want; } bad++; }
    }
    free(rb);
    result(name, !e && !bad, "%dx%d pitch %d off %#x: %d/%d pixels differ (%d match with R/B swapped); first at (%d,%d) got %04x want %04x; readback err %#x",
           tw, th, pitch, off, bad, tw * th, swapped, first < 0 ? -1 : first % tw, first < 0 ? -1 : first / tw, got0, want0, e);
    // direct textures are never deleted (the library crashes unlinking them: texturePriorityListRemove)
    p_eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); p_eglDestroySurface(dpy, s);
}

// ---- native window in the reserve
static egl_native_window_t win;
static uint32_t winOff[2]; static int winCur, swaps;
static void nop(egl_native_window_t*) {}
static void nopRect(egl_native_window_t*, int, int, int, int) {}
static uint32_t nextBuf(egl_native_window_t*) { return 0; }
static uint32_t swapCb(egl_native_window_t* w) { swaps++; winCur ^= 1; w->offset = winOff[winCur]; return 0; }
static EGLSurface windowSurface(int w, int h, uint32_t off0, uint32_t off1) {
    memset(&win, 0, sizeof win);
    win.magic = 0x600913; win.version = sizeof win; win.width = w; win.height = h; win.stride = w;
    win.format = 4;   // PIXEL_FORMAT_RGB_565
    winOff[0] = off0; winOff[1] = off1; winCur = 0; win.offset = off0;
    win.xdpi = win.ydpi = 160; win.fps = 60; win.base = (intptr_t)(ebi + off0); win.fd = -1;
    win.memory_type = 1;   // NATIVE_MEMORY_TYPE_GPU
    win.incRef = nop; win.decRef = nop; win.swapBuffers = swapCb; win.setSwapRectangle = nopRect;
    win.nextBuffer = nextBuf; win.connect = nop; win.disconnect = nop;
    EGLSurface s = p_qcomCreateWindow(dpy, cfg565, &win, nullptr);
    if (s == EGL_NO_SURFACE || !p_eglMakeCurrent(dpy, s, s, ctx)) { printf("window surface failed %#x\n", p_eglGetError()); return EGL_NO_SURFACE; }
    return s;
}

// renders a band of clear colour (blue) and a direct-textured layer below it into frame 0 of a window in the
// reserve, swaps (the blob waits for the GPU interrupt), then reads frame 0 through the CPU mapping. Accepts
// either row order (top-down = memory row 0 is GL's top row) and reports which one the blob uses.
static void windowCheck(bool rgb565tex) {
    const char* name = rgb565tex ? "window-565" : "window-8888";
    const int W = 320, H = 480, P = 512, bpp = rgb565tex ? 2 : 4, B = 24;
    const uint32_t f0 = 0, f1 = 0x4b000, tex = 0x96000;   // two 300 KB frames, then the layer
    int th = H - B; if (tex + P * th * bpp > reserve) th = (reserve - tex) / (P * bpp);
    if (th < 16) { result(name, false, "reserve too small"); return; }
    memset(ebi + f0, 0x55, W * H * 2); memset(ebi + f1, 0x55, W * H * 2);
    fill(tex, P, th, rgb565tex, true);
    EGLSurface s = windowSurface(W, H, f0, f1); if (s == EGL_NO_SURFACE) { result(name, false, "no surface"); return; }
    ortho(W, H); p_glClearColor(0, 0, 1, 1); p_glClear(GL_COLOR_BUFFER_BIT);
    p_glEnable(GL_TEXTURE_2D); p_glTexEnvx(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    GLenum e; GLuint t = directTex(tex, rgb565tex, P, th, &e); (void)t;
    if (e) { result(name, false, "direct texture error %#x", e); p_eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); p_eglDestroySurface(dpy, s); return; }
    quad(0, H - B - th, W, H - B, W, th, P, th);   // GL y up: band = top B rows, layer right below it
    int sw0 = swaps; bool ok = p_eglSwapBuffers(dpy, s);
    const uint16_t* fb = (const uint16_t*)(ebi + f0);
    int bad[2] = { 0, 0 }, first[2] = { -1, -1 }; uint16_t g[2] = { 0, 0 };
    for (int m = 0; m < H; m++) for (int x = 0; x < W; x++) {
        uint16_t got = fb[m * W + x];
        for (int o = 0; o < 2; o++) {
            int r = o ? H - 1 - m : m;   // o=0: memory row m is the m-th row from the top
            uint16_t want = r < B ? 0x001f : r < B + th ? (rgb565tex ? pat565(x, r - B) : to565(pat8888(x, r - B, true))) : 0x001f;
            if (got != want) { if (first[o] < 0) { first[o] = m * W + x; g[o] = got; } bad[o]++; }
        }
    }
    const int o = bad[1] < bad[0];
    result(name, ok && !bad[o] && swaps == sw0 + 1,
           "swap %d (callbacks %d); frame at EBI %#x, %s rows: %d/%d pixels differ (other order: %d); first bad (%d,%d)=%04x; next offset %#x",
           ok, swaps - sw0, f0, o ? "bottom-up" : "top-down", bad[o], W * H, bad[!o],
           first[o] < 0 ? -1 : first[o] % W, first[o] < 0 ? -1 : first[o] / W, g[o], (unsigned)win.offset);
    // direct textures are never deleted (the library crashes unlinking them: texturePriorityListRemove)
    p_eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); p_eglDestroySurface(dpy, s);
}

static void perf(bool rgb565tex, int frames) {
    const int W = 320, H = 480, P = 512;
    const uint32_t f0 = 0, f1 = 0x4b000, l0 = 0x96000, bar = l0 + P * H * 2, l2 = bar + P * 24 * 4 + 0x1000;
    const bool full = l2 + P * H * 4 <= reserve;
    fill(l0, P, H, rgb565tex, true); fill(bar, P, 24, false, false);
    if (full) fill(l2, P, H, false, false);
    EGLSurface s = windowSurface(W, H, f0, f1); if (s == EGL_NO_SURFACE) { result("perf", false, "no surface"); return; }
    ortho(W, H); p_glEnable(GL_TEXTURE_2D); p_glTexEnvx(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    p_glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);   // premultiplied, as SurfaceFlinger
    GLenum e0, e1, e2 = 0;
    GLuint t0 = directTex(l0, rgb565tex, P, H, &e0), t1 = directTex(bar, false, P, 24, &e1), t2 = 0;
    if (full) t2 = directTex(l2, false, P, H, &e2);
    if (e0 || e1 || e2) { result("perf", false, "direct texture errors %#x %#x %#x", e0, e1, e2); return; }
    struct { const char* name; int layers; bool finish; } cases[] = {
        { "perf-A-1layer-swap", 1, false }, { "perf-B-2layers-swap", 2, false }, { "perf-C-3layers-swap", 3, false },
        { "perf-A-1layer-finish", 1, true }, { "perf-C-3layers-finish", 3, true } };
    for (auto& c : cases) {
        if (c.layers == 3 && !full) { printf("skip %s: reserve %#zx too small for a full-screen RGBA layer\n", c.name, reserve); continue; }
        double w0 = now(CLOCK_MONOTONIC), c0 = now(CLOCK_PROCESS_CPUTIME_ID);
        int sw0 = swaps;
        for (int i = 0; i < frames; i++) {
            p_glDisable(GL_BLEND); p_glBindTexture(GL_TEXTURE_2D, t0); quad(0, 0, W, H, W, H, P, H);
            if (c.layers >= 3) { p_glEnable(GL_BLEND); p_glBindTexture(GL_TEXTURE_2D, t2); quad(0, 0, W, H, W, H, P, H); }
            if (c.layers >= 2) { p_glEnable(GL_BLEND); p_glBindTexture(GL_TEXTURE_2D, t1); quad(0, H - 24, W, H, W, 24, P, 24); }
            if (c.finish) p_glFinish(); else p_eglSwapBuffers(dpy, s);
        }
        if (!c.finish) p_glFinish();
        double w = now(CLOCK_MONOTONIC) - w0, cpu = now(CLOCK_PROCESS_CPUTIME_ID) - c0;
        GLenum e = glerr();
        result(c.name, !e, "%s layer: %d frames, %.2f ms/frame wall, %.2f ms/frame process CPU (%.0f %%), swaps %d, err %#x",
               rgb565tex ? "565" : "8888", frames, w / frames, cpu / frames, 100 * cpu / w, swaps - sw0, e);
    }
    p_eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); p_eglDestroySurface(dpy, s);
}

// pool buffers as gralloc.herohw3d uses them: HW3D_ALLOC dma-bufs, mapped by the CPU (cached unless
// msm_hw3d.pool_cached=0), written, DMA_BUF_IOCTL_SYNC END, then sampled by the GPU. One in EBI and one in SMI
// (an EBI-sized filler pushes the second into SMI). s13h-k5: a Calculator buffer drawn black by the GPU.
struct hw3d_alloc_u { uint32_t size, flags; int32_t fd; uint32_t offset; };
#define HW3D_ALLOC_U _IOWR('h', 0x83, struct hw3d_alloc_u)
static void poolCheck() {
    int pool = open("/dev/msm_hw3dm", O_RDWR | O_CLOEXEC);
    if (pool < 0) { result("pool", false, "open: %s", strerror(errno)); return; }
    const uint32_t bytes = 512 * 48 * 4;
    hw3d_alloc_u ebiBuf = { bytes, 0, -1, 0 }, filler = { 0, 0, -1, 0 }, smiBuf = { bytes, 0, -1, 0 };
    if (ioctl(pool, HW3D_ALLOC_U, &ebiBuf)) { result("pool", false, "alloc: %s", strerror(errno)); close(pool); return; }
    // fill the rest of EBI so the next buffer comes from SMI
    for (uint32_t sz = 0x600000; sz >= 0x10000 && filler.fd < 0; sz -= 0x10000) {
        filler.size = sz; if (ioctl(pool, HW3D_ALLOC_U, &filler)) filler.fd = -1; }
    if (ioctl(pool, HW3D_ALLOC_U, &smiBuf)) smiBuf.fd = -1;
    printf("pool buffers: EBI-side %#x, filler %#x (%#x), second %#x\n", ebiBuf.offset, filler.offset, filler.size, smiBuf.offset);
    hw3d_alloc_u* bufs[2] = { &ebiBuf, &smiBuf };
    const char* names[2] = { "pool-cpu-cached-first", "pool-cpu-cached-second" };
    for (int k = 0; k < 2; k++) {
        hw3d_alloc_u* b = bufs[k];
        if (b->fd < 0) { result(names[k], false, "no buffer"); continue; }
        uint32_t* p = (uint32_t*)mmap(nullptr, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, b->fd, 0);
        if (p == MAP_FAILED) { result(names[k], false, "mmap: %s", strerror(errno)); continue; }
        struct { uint64_t flags; } sy = { 0 | 3 };   // START | READ | WRITE (as a gralloc lock)
        ioctl(b->fd, _IOW('b', 0, uint64_t), &sy);
        for (int y = 0; y < 48; y++) for (int x = 0; x < 512; x++) p[y * 512 + x] = pat8888(x, y, true);
        sy.flags = 4 | 3;   // END
        ioctl(b->fd, _IOW('b', 0, uint64_t), &sy);
        skipFill = true;
        char nm[96]; snprintf(nm, sizeof nm, "%s-%s", names[k], b->offset >= ebiLen ? "smi" : "ebi");
        directCheck(nm, b->offset, false, 320, 48, 512);
        skipFill = false;
        munmap(p, b->size);
    }
    hw3d_alloc_u* all3[3] = { &ebiBuf, &filler, &smiBuf };
    for (auto* b : all3) if (b->fd >= 0) close(b->fd);
    close(pool);
}

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: hwcprobe LIB [info|direct|window|perf|all] [reserve_hex] [frames]\n"); return 2; }
    const char* mode = argc > 2 ? argv[2] : "all";
    if (argc > 3) reserve = strtoul(argv[3], nullptr, 16);
    int frames = argc > 4 ? atoi(argv[4]) : 60;
    setvbuf(stdout, nullptr, _IOLBF, 0);
    if (!load(argv[1])) return 1;
    dpy = p_eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!p_eglInitialize(dpy, nullptr, nullptr)) { printf("eglInitialize failed %#x\n", p_eglGetError()); return 1; }
    printf("EGL %s | %s\n", p_eglQueryString(dpy, EGL_VERSION), p_eglQueryString(dpy, EGL_EXTENSIONS));
    const EGLint ca[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT | EGL_WINDOW_BIT, EGL_RED_SIZE, 5, EGL_GREEN_SIZE, 6,
                          EGL_BLUE_SIZE, 5, EGL_ALPHA_SIZE, 0, EGL_DEPTH_SIZE, 0, EGL_NONE };
    EGLint n = 0;
    if (!p_eglChooseConfig(dpy, ca, &cfg565, 1, &n) || !n) { printf("no RGB565 window+pbuffer config %#x\n", p_eglGetError()); return 1; }
    ctx = p_eglCreateContext(dpy, cfg565, EGL_NO_CONTEXT, nullptr);
    if (ctx == EGL_NO_CONTEXT) { printf("context failed\n"); return 1; }
    if (!findRegions()) { printf("no hw3d EBI mapping in this process\n"); return 1; }
    printf("reserve %#zx (EBI offsets below this are gralloc's; GPU address = offset + %#x)\n", reserve, GPU_BASE);
    if (reserve > ebiLen) { printf("reserve beyond EBI\n"); return 1; }
    {   // hw3d cleared EBI when the blob mapped it: anything non-zero below the reserve is the blob's own.
        // With the gralloc pool (msm_hw3d.pool_kb, HWC.md) the pool part is not cleared on mmap: clear it here
        // (only while no pool buffer exists: the regular image's gralloc never allocates from it)
        // (the pool's own counters must show no buffer: only the regular gralloc is running)
        auto param = [](const char* n) { char v[32] = ""; FILE* f = fopen(n, "r");
            if (f) { if (!fgets(v, sizeof v, f)) v[0] = 0; fclose(f); } return (size_t)atoi(v) << 10; };
        const size_t pe = param("/sys/module/msm_hw3d/parameters/pool_kb"), ps = param("/sys/module/msm_hw3d/parameters/pool_smi_kb");
        if (pe || ps) {
            char st[160] = ""; FILE* f = fopen("/sys/devices/platform/soc/a0000000.gpu/pool", "r");
            if (f) { if (!fgets(st, sizeof st, f)) st[0] = 0; fclose(f); }
            if (!strstr(st, "used 0 ")) { printf("REFUSED: pool in use (%s)\n", st); return 1; }
            printf("pool EBI %zu KiB, SMI %zu KiB: clearing them (the library's arenas overlap them)\n", pe >> 10, ps >> 10);
            memset(ebi, 0, pe < ebiLen ? pe : ebiLen);
            if (smi && ps) memset(smi, 0, ps < smiLen ? ps : smiLen);
            memset(ebi, 0, reserve);
        }
        EGLSurface s = pbuffer(16, 16);   // let it allocate its render surfaces first
        if (s != EGL_NO_SURFACE) { p_eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); p_eglDestroySurface(dpy, s); }
        const uint32_t* w = (const uint32_t*)ebi;
        for (size_t i = 0; i < reserve / 4; i++) if (w[i]) {
            printf("REFUSED: EBI offset %#zx below the reserve is in use (%#x)\n", i * 4, w[i]); chunkMap("EBI", ebi, ebiLen); return 1; }
    }
    bool all = !strcmp(mode, "all");
    if (all || !strcmp(mode, "info")) {
        EGLint nc = 0; EGLConfig cs[32]; p_eglGetConfigs(dpy, cs, 32, &nc);
        for (int i = 0; i < nc; i++) {
            EGLint r, g, b, a, d, st, id; p_eglGetConfigAttrib(dpy, cs[i], EGL_RED_SIZE, &r); p_eglGetConfigAttrib(dpy, cs[i], EGL_GREEN_SIZE, &g);
            p_eglGetConfigAttrib(dpy, cs[i], EGL_BLUE_SIZE, &b); p_eglGetConfigAttrib(dpy, cs[i], EGL_ALPHA_SIZE, &a);
            p_eglGetConfigAttrib(dpy, cs[i], EGL_DEPTH_SIZE, &d); p_eglGetConfigAttrib(dpy, cs[i], EGL_SURFACE_TYPE, &st);
            p_eglGetConfigAttrib(dpy, cs[i], EGL_CONFIG_ID, &id);
            printf("config %d: id %d rgba %d%d%d%d depth %d surface %#x%s\n", i, id, r, g, b, a, d, st, cs[i] == cfg565 ? " (chosen)" : "");
        }
        EGLSurface s = pbuffer(16, 16);
        if (s != EGL_NO_SURFACE) {
            printf("GL %s | %s | %s\n", p_glGetString(GL_VERSION), p_glGetString(GL_RENDERER), p_glGetString(GL_EXTENSIONS));
            p_eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); p_eglDestroySurface(dpy, s);
        }
        chunkMap("EBI", ebi, ebiLen); if (smi) chunkMap("SMI", smi, smiLen);
        const char* ext = (const char*)p_eglQueryString(dpy, EGL_EXTENSIONS);
        result("info", ext != nullptr, "ebi %#zx smi %#zx", ebiLen, smiLen);
    }
    if (all || !strcmp(mode, "direct")) {
        directCheck("direct-8888-256x64", 0, false, 256, 64, 256);
        directCheck("direct-8888-64x60-npot", 0x20000, false, 64, 60, 64);
        directCheck("direct-565-256x64", 0x40000, true, 256, 64, 256);
        directCheck("direct-565-320x48-pitch512", 0x60000, true, 320, 48, 512);
        directCheck("direct-8888-320x48-pitch512", 0x80000, false, 320, 48, 512);
        // the SMI part of the pool (msm_hw3d.pool_smi_kb): GPU offset = EBI length + SMI offset
        if (smi && smiLen) {
            directCheck("direct-smi-8888-320x48-pitch512", uint32_t(ebiLen) + 0x10000, false, 320, 48, 512);
            directCheck("direct-smi-565-320x48-pitch512", uint32_t(ebiLen) + 0x40000, true, 320, 48, 512);
        }
    }
    if (all || !strcmp(mode, "window")) { windowCheck(false); windowCheck(true); }
    if (!strcmp(mode, "pool")) poolCheck();
    if (all || !strcmp(mode, "perf")) { perf(true, frames); }
    if (all || !strcmp(mode, "info")) { chunkMap("EBI-after", ebi, ebiLen); if (smi) chunkMap("SMI-after", smi, smiLen); }
    printf("DONE fails=%d swaps=%d\n", fails, swaps);
    return fails ? 3 : 0;
}
