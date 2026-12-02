// hwcscene LAYERS SECONDS [MODE] : a composition-only benchmark through the real BufferQueue -> SurfaceFlinger ->
// (HWC) path, without Java (hero-art stage 13h, HWC.md). Puts LAYERS full-screen surfaces on top of everything:
// layer 0 opaque RGB565, layers 1.. translucent RGBA8888 (premultiplied, alpha 0.5 and 0.75 bands), drawn once.
// Then, for SECONDS, moves the top layer by one pixel per frame (setPosition in a transaction): SurfaceFlinger
// recomposes every layer for every frame while the client draws nothing, so the frame rate and SurfaceFlinger's
// CPU are the cost of composition. MODE "post" instead re-posts the bottom buffer each frame (a 1-layer redraw
// with no geometry change). Prints "RESULT layers=N frames=F secs=S fps=X" (frames = transactions completed;
// the hook reads SurfaceFlinger's own frame counter too).
#include <android/native_window.h>
#include <binder/ProcessState.h>
#include <gui/ISurfaceComposer.h>
#include <gui/SurfaceComposerClient.h>
#include <gui/SurfaceControl.h>
#include <gui/Surface.h>
#include <utils/String8.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
using namespace android;

static double now() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

int main(int argc, char** argv) {
    const int n = argc > 1 ? atoi(argv[1]) : 2, secs = argc > 2 ? atoi(argv[2]) : 20;
    const bool post = argc > 3 && !strcmp(argv[3], "post");
    if (n < 1 || n > 4) { fprintf(stderr, "usage: hwcscene LAYERS(1-4) SECONDS [move|post]\n"); return 2; }
    ProcessState::self()->startThreadPool();
    sp<SurfaceComposerClient> client = new SurfaceComposerClient;
    if (client->initCheck()) return 1;
    sp<SurfaceControl> sc[4];
    for (int i = 0; i < n; i++) {
        sc[i] = client->createSurface(String8::format("HeroHwcScene%d", i), 320, 480,
                                      i ? PIXEL_FORMAT_RGBA_8888 : PIXEL_FORMAT_RGB_565);
        if (!sc[i].get() || !sc[i]->isValid()) return 1;
    }
    SurfaceComposerClient::openGlobalTransaction();
    for (int i = 0; i < n; i++) { sc[i]->setLayer(0x40000000 + i); sc[i]->setPosition(0, 0); sc[i]->show(); }
    SurfaceComposerClient::closeGlobalTransaction(true);
    ANativeWindow_Buffer b;
    for (int i = 0; i < n; i++) {
        sp<Surface> s = sc[i]->getSurface();
        if (s->lock(&b, nullptr)) return 1;
        for (int y = 0; y < b.height; ++y) for (int x = 0; x < b.width; ++x) {
            if (!i) static_cast<uint16_t*>(b.bits)[y * b.stride + x] = ((x / 20 + y / 20) & 1) ? 0x07e0 : 0x001f;
            else {   // premultiplied: alpha 0x80 or 0xc0 in bands, a different colour per layer
                const uint32_t a = (y / 40) & 1 ? 0xc0 : 0x80, c = (a * (i == 1 ? 1 : 0)) | ((a * (i == 2)) << 8) | ((a * (i == 3)) << 16);
                static_cast<uint32_t*>(b.bits)[y * b.stride + x] = c | a << 24;
            }
        }
        if (s->unlockAndPost()) return 1;
    }
    usleep(500000);
    sp<Surface> bottom = sc[0]->getSurface();
    int frames = 0;
    const double t0 = now();
    while (now() - t0 < secs) {
        if (post) {
            if (bottom->lock(&b, nullptr)) return 1;
            static_cast<uint16_t*>(b.bits)[frames % (b.height * b.stride)] ^= 0xffff;   // one pixel
            if (bottom->unlockAndPost()) return 1;
        } else {
            SurfaceComposerClient::openGlobalTransaction();
            sc[n - 1]->setPosition(frames & 1, 0);
            SurfaceComposerClient::closeGlobalTransaction(true);   // synchronous: waits for the composition
        }
        frames++;
    }
    const double s = now() - t0;
    printf("RESULT layers=%d mode=%s frames=%d secs=%.1f fps=%.1f\n", n, post ? "post" : "move", frames, s, frames / s);
    fflush(stdout);
    return 0;
}
