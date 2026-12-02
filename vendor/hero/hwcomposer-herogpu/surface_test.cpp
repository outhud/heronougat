// Exercise the real BufferQueue -> SurfaceFlinger -> HWC pipeline without Java.
#include <android/native_window.h>
#include <binder/ProcessState.h>
#include <gui/SurfaceComposerClient.h>
#include <gui/SurfaceControl.h>
#include <gui/Surface.h>
#include <utils/String8.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
using namespace android;

int main() {
    ProcessState::self()->startThreadPool();
    sp<SurfaceComposerClient> client = new SurfaceComposerClient;
    if (client->initCheck()) return 1;
    sp<SurfaceControl> base = client->createSurface(String8("HeroGpuIntegration565"),320,480,PIXEL_FORMAT_RGB_565);
    sp<SurfaceControl> alpha = client->createSurface(String8("HeroGpuIntegrationAlpha"),120,120,PIXEL_FORMAT_RGBA_8888);
    if (!base.get() || !alpha.get() || !base->isValid() || !alpha->isValid()) return 1;
    SurfaceComposerClient::openGlobalTransaction();
    base->setLayer(0x40000000); base->show();
    alpha->setLayer(0x40000001); alpha->setPosition(40,60); alpha->show();
    SurfaceComposerClient::closeGlobalTransaction(true);
    sp<Surface> bg = base->getSurface(), fg = alpha->getSurface();
    ANativeWindow_Buffer b;
    if (fg->lock(&b,nullptr)) return 1;
    for (int y=0;y<b.height;++y) for (int x=0;x<b.width;++x)
        static_cast<uint32_t*>(b.bits)[y*b.stride+x] = 0x80000080; // premultiplied half red
    if (fg->unlockAndPost()) return 1;
    for (int frame=0;frame<30;++frame) {
        if (bg->lock(&b,nullptr)) return 1;
        for (int y=0;y<b.height;++y) for (int x=0;x<b.width;++x)
            static_cast<uint16_t*>(b.bits)[y*b.stride+x] = ((x+frame*8)/32)%2 ? 0x07e0 : 0x001f;
        if (bg->unlockAndPost()) return 1;
        usleep(100000);
    }
    puts("PASS: submitted 30 RGB565 frames beneath a premultiplied RGBA layer");
    fflush(stdout);
    sleep(15); // allow dumpsys to inspect both layers before they are destroyed
    return 0;
}
