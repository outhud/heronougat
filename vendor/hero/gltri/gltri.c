// gltri LIB.so [N] : the minimal OpenGL ES 1.1 test of HWACCEL.md (stage 6). dlopen()s a GLES 1.x library
// that exports EGL (Android 2.x style: libGLES_qcom.so, or 7.1's software libGLES_android.so as the
// reference), renders N frames of a smooth-shaded triangle on grey into a 64x64 RGB565 pbuffer, reads the
// pixels back and prints probes, a checksum and the time per frame. Exit 0 if the probes look right.
// env GLTRI_HEAVY=1: 256x256 and 20 full-screen alpha-blended quads per frame (fill-rate test).
// env GLTRI_SDK=22: lower the target SDK before dlopen (needed for libraries with text relocations).
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include <EGL/egl.h>
#include <GLES/gl.h>

static int W = 64, H = 64;
#define SYM(name) name##_t name = (name##_t)dlsym(lib, #name); if (!name) { printf("missing %s\n", #name); return 2; }
typedef EGLDisplay (*eglGetDisplay_t)(EGLNativeDisplayType);
typedef EGLBoolean (*eglInitialize_t)(EGLDisplay, EGLint*, EGLint*);
typedef EGLBoolean (*eglChooseConfig_t)(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*);
typedef EGLSurface (*eglCreatePbufferSurface_t)(EGLDisplay, EGLConfig, const EGLint*);
typedef EGLContext (*eglCreateContext_t)(EGLDisplay, EGLConfig, EGLContext, const EGLint*);
typedef EGLBoolean (*eglMakeCurrent_t)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
typedef EGLint (*eglGetError_t)(void);
typedef const char* (*eglQueryString_t)(EGLDisplay, EGLint);
typedef EGLBoolean (*eglTerminate_t)(EGLDisplay);
typedef const GLubyte* (*glGetString_t)(GLenum);
typedef void (*glClearColor_t)(GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (*glClear_t)(GLbitfield);
typedef void (*glEnableClientState_t)(GLenum);
typedef void (*glVertexPointer_t)(GLint, GLenum, GLsizei, const void*);
typedef void (*glColorPointer_t)(GLint, GLenum, GLsizei, const void*);
typedef void (*glDrawArrays_t)(GLenum, GLint, GLsizei);
typedef void (*glFinish_t)(void);
typedef void (*glViewport_t)(GLint, GLint, GLsizei, GLsizei);
typedef void (*glReadPixels_t)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*);
typedef GLenum (*glGetError_t)(void);
typedef void (*glShadeModel_t)(GLenum);
typedef void (*glEnable_t)(GLenum);
typedef void (*glDisable_t)(GLenum);
typedef void (*glBlendFunc_t)(GLenum, GLenum);

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: gltri LIB.so [N]\n"); return 2; }
    int n = argc > 2 ? atoi(argv[2]) : 100;
    setvbuf(stdout, NULL, _IONBF, 0);
    // The 2010 blob has 327 text relocations (DT_TEXTREL); 7.1's linker allows them only for a target
    // SDK of 22 or lower, as for old apps (zygote makes the same call).
    extern void android_set_application_target_sdk_version(uint32_t);
    if (getenv("GLTRI_SDK")) android_set_application_target_sdk_version(atoi(getenv("GLTRI_SDK")));
    void* lib = dlopen(argv[1], RTLD_NOW);
    if (!lib) { printf("dlopen: %s\n", dlerror()); return 2; }
    SYM(eglGetDisplay) SYM(eglInitialize) SYM(eglChooseConfig) SYM(eglCreatePbufferSurface)
    SYM(eglCreateContext) SYM(eglMakeCurrent) SYM(eglGetError) SYM(eglQueryString) SYM(eglTerminate)
    SYM(glGetString) SYM(glClearColor) SYM(glClear) SYM(glEnableClientState) SYM(glVertexPointer)
    SYM(glColorPointer) SYM(glDrawArrays) SYM(glFinish) SYM(glViewport) SYM(glReadPixels) SYM(glGetError)
    SYM(glShadeModel) SYM(glEnable) SYM(glBlendFunc) SYM(glDisable)
    int heavy = getenv("GLTRI_HEAVY") != NULL;   /* 256x256, 20 full-screen alpha-blended quads per frame */
    if (heavy) W = H = 256;
    printf("loaded %s\n", argv[1]);
    EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj = 0, min = 0;
    if (!eglInitialize(d, &maj, &min)) { printf("eglInitialize failed 0x%x\n", eglGetError()); return 1; }
    printf("EGL %d.%d vendor=%s version=%s\n", maj, min, eglQueryString(d, EGL_VENDOR), eglQueryString(d, EGL_VERSION));
    const EGLint ca[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 5, EGL_GREEN_SIZE, 6, EGL_BLUE_SIZE, 5, EGL_NONE };
    EGLConfig cfg; EGLint nc = 0;
    if (!eglChooseConfig(d, ca, &cfg, 1, &nc) || nc < 1) { printf("eglChooseConfig failed 0x%x n=%d\n", eglGetError(), nc); return 1; }
    const EGLint sa[] = { EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE };
    EGLSurface s = eglCreatePbufferSurface(d, cfg, sa);
    if (s == EGL_NO_SURFACE) { printf("eglCreatePbufferSurface failed 0x%x\n", eglGetError()); return 1; }
    EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, NULL);
    if (c == EGL_NO_CONTEXT) { printf("eglCreateContext failed 0x%x\n", eglGetError()); return 1; }
    if (!eglMakeCurrent(d, s, s, c)) { printf("eglMakeCurrent failed 0x%x\n", eglGetError()); return 1; }
    printf("GL vendor=%s renderer=%s version=%s\n", glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(GL_VERSION));
    static const GLfloat v[] = { -0.8f, -0.8f, 0.8f, -0.8f, 0.0f, 0.8f };
    static const GLubyte col[] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255 };
    glViewport(0, 0, W, H);
    glShadeModel(GL_SMOOTH);
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);
    glVertexPointer(2, GL_FLOAT, 0, v);
    glColorPointer(4, GL_UNSIGNED_BYTE, 0, col);
    double t0 = now();
    for (int i = 0; i < n; i++) {
        glClearColor(0.5f, 0.5f, 0.5f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        if (heavy) {
            static const GLfloat q[] = { -1, -1, 1, -1, -1, 1, 1, -1, 1, 1, -1, 1 };
            static const GLubyte qc[] = { 255, 255, 255, 12, 255, 255, 255, 12, 255, 255, 255, 12,
                                          255, 255, 255, 12, 255, 255, 255, 12, 255, 255, 255, 12 };
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glVertexPointer(2, GL_FLOAT, 0, q);
            glColorPointer(4, GL_UNSIGNED_BYTE, 0, qc);
            for (int k = 0; k < 20; k++) glDrawArrays(GL_TRIANGLES, 0, 6);
            glDisable(GL_BLEND);
            glVertexPointer(2, GL_FLOAT, 0, v);
            glColorPointer(4, GL_UNSIGNED_BYTE, 0, col);
        }
        glFinish();
    }
    double dt = now() - t0;
    uint8_t* px = malloc(W * H * 4);
    glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
    GLenum ge = glGetError();
    uint32_t sum = 0;
    for (int i = 0; i < W * H * 4; i++) sum = sum * 31 + px[i];
    #define P(x, y) px[((y) * W + (x)) * 4 + 0], px[((y) * W + (x)) * 4 + 1], px[((y) * W + (x)) * 4 + 2]
    printf("glError=0x%x frames=%d %.3f ms/frame checksum=%08x\n", ge, n, dt * 1000 / n, sum);
    printf("corner(1,1)=%d,%d,%d centre(32,28)=%d,%d,%d nearRed(10,8)=%d,%d,%d nearGreen(53,8)=%d,%d,%d nearBlue(32,54)=%d,%d,%d\n",
           P(1, 1), P(32, 28), P(10, 8), P(53, 8), P(32, 54));
    for (int y = H - 4; y >= 0; y -= 4) {      // a 16x16 ASCII picture: . grey, R/G/B dominant colour
        for (int x = 0; x < W; x += 4) {
            uint8_t* p = &px[(y * W + x) * 4];
            char ch = '.';
            if (!(abs(p[0] - p[1]) < 24 && abs(p[1] - p[2]) < 24)) ch = p[0] >= p[1] && p[0] >= p[2] ? 'R' : p[1] >= p[2] ? 'G' : 'B';
            putchar(ch);
        }
        putchar('\n');
    }
    int grey = abs(px[4 + 0] - 128) < 16 && abs(px[4 + 1] - 128) < 16 && abs(px[4 + 2] - 128) < 16;
    int tri = !(abs(px[(28 * W + 32) * 4] - px[(28 * W + 32) * 4 + 1]) < 8 && abs(px[(28 * W + 32) * 4 + 1] - px[(28 * W + 32) * 4 + 2]) < 8);
    printf("RESULT: %s (background grey %s, triangle coloured %s)\n", grey && tri && ge == 0 ? "PASS" : "FAIL", grey ? "yes" : "no", tri ? "yes" : "no");
    eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglTerminate(d);
    return grey && tri && ge == 0 ? 0 : 1;
}
