// Private GLES 1 compositor: no Android EGL loader, EGLImages, or native-window ABI.
#pragma once
#include <EGL/egl.h>
#include <GLES/gl.h>
#include <hardware/hwcomposer.h>
#include <stdint.h>
#include <vector>

class HeroGpu {
public:
    HeroGpu() = default;
    ~HeroGpu();
    bool init(const char* library, int width, int height);
    bool begin();
    bool draw(size_t slot, const void* pixels, int width, int height, int stride,
              int format, const hwc_layer_1_t& layer);
    bool readback(uint16_t* pixels, int stride);
    void end();
    int maxTexture() const { return maxTexture_; }
private:
    struct Texture { GLuint name = 0; int width = 0, height = 0, format = 0; };
    void* lib_ = nullptr;
    EGLDisplay display_ = EGL_NO_DISPLAY;
    EGLSurface surface_ = EGL_NO_SURFACE;
    EGLContext context_ = EGL_NO_CONTEXT;
    int width_ = 0, height_ = 0, maxTexture_ = 0;
    bool current_ = false;
    std::vector<Texture> textures_;
    std::vector<uint8_t> scratch_, readback_;
#define HERO_EGL_FUNCS(X) \
    X(eglGetDisplay) X(eglInitialize) X(eglChooseConfig) X(eglCreatePbufferSurface) \
    X(eglCreateContext) X(eglMakeCurrent) X(eglDestroyContext) X(eglDestroySurface) X(eglTerminate)
#define HERO_GL_FUNCS(X) \
    X(glGetString) X(glGetIntegerv) X(glGetError) X(glViewport) X(glMatrixMode) X(glLoadIdentity) \
    X(glOrthof) X(glClearColor) X(glClear) X(glEnable) X(glDisable) X(glEnableClientState) \
    X(glVertexPointer) X(glTexCoordPointer) X(glColor4f) X(glBlendFunc) X(glScissor) \
    X(glGenTextures) X(glDeleteTextures) X(glBindTexture) X(glTexParameteri) X(glPixelStorei) \
    X(glTexImage2D) X(glTexSubImage2D) X(glDrawArrays) X(glFinish) X(glReadPixels) X(glTexEnvx)
#define DECLARE(name) decltype(&::name) name##_ = nullptr;
    HERO_EGL_FUNCS(DECLARE)
    HERO_GL_FUNCS(DECLARE)
#undef DECLARE
};
