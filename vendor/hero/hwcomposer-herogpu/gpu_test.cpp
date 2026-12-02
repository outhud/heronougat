// Pixel assertions for the exact backend used by HWC. Run against libagl and
// the private QCOM blob, including a full 320x480 pbuffer before enabling HWC.
#include "gpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <vector>

static int failures = 0;
static void pixel(const std::vector<uint16_t>& out, int stride, int x, int y,
                  int r, int g, int b, const char* label) {
    uint16_t p = out[y * stride + x];
    int pr = ((p >> 11) & 31) * 255 / 31, pg = ((p >> 5) & 63) * 255 / 63, pb = (p & 31) * 255 / 31;
    if (abs(pr-r) > 18 || abs(pg-g) > 18 || abs(pb-b) > 18) {
        printf("FAIL %s at %d,%d: %d,%d,%d expected %d,%d,%d\n", label, x,y,pr,pg,pb,r,g,b);
        ++failures;
    }
}
int main(int argc, char** argv) {
    if (argc < 2) { printf("usage: herogpu-test LIB.so [width height]\n"); return 2; }
    const int w = argc > 2 ? atoi(argv[2]) : 64, h = argc > 3 ? atoi(argv[3]) : 64;
    if (w < 16 || h < 16 || w > 1024 || h > 1024) return 2;
    HeroGpu gpu;
    if (!gpu.init(argv[1], w, h)) { puts("FAIL init"); return 1; }
    std::vector<uint16_t> out((w+3)*h, 0x1234), src(6*4, 0);
    for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x)
        src[y*6+x] = y < 2 ? (x < 2 ? 0xf800 : 0x07e0) : (x < 2 ? 0x001f : 0xffff);
    hwc_layer_1_t l = {};
    l.sourceCrop = {0, 0, 4, 4}; l.displayFrame = {0, 0, w, h};
    hwc_rect_t visible = l.displayFrame;
    l.visibleRegionScreen = {1, &visible}; l.blending = HWC_BLENDING_NONE;
    // Independent expected corner order: TL, TR, BL, BR for all Android transforms.
    const int expected[8][4] = {{0,1,2,3},{1,0,3,2},{2,3,0,1},{3,2,1,0},
                              {2,0,3,1},{3,1,2,0},{0,2,1,3},{1,3,0,2}};
    const int rgb[4][3] = {{255,0,0},{0,255,0},{0,0,255},{255,255,255}};
    for (int tr = 0; tr < 8; ++tr) {
        l.transform = tr;
        if (!gpu.begin() || !gpu.draw(0, src.data(), 4,4,6,HAL_PIXEL_FORMAT_RGB_565,l) ||
            !gpu.readback(out.data(),w+3)) { puts("FAIL transformed draw"); return 1; }
        gpu.end();
        for (int i = 0; i < 4; ++i) {
            const int* c = rgb[expected[tr][i]];
            pixel(out,w+3,(i&1)?w-4:3,(i&2)?h-4:3,c[0],c[1],c[2],"transform/stride");
        }
    }
    // Non-power-of-two texture, cropped source, clipped output, BGRA swizzle,
    // texture slot resizing, and coverage alpha.
    std::vector<uint8_t> rgba(5*3*4,0);
    for (int i = 0; i < 5*3; ++i) { rgba[i*4] = 255; rgba[i*4+3] = 128; }
    l.transform = 0; l.sourceCrop = {1,0,3,3}; visible = {0,0,w/2,h};
    l.blending = HWC_BLENDING_COVERAGE;
    if (!gpu.begin() || !gpu.draw(0,rgba.data(),3,3,5,HAL_PIXEL_FORMAT_BGRA_8888,l) ||
        !gpu.readback(out.data(),w+3)) { puts("FAIL clipped draw"); return 1; }
    gpu.end();
    pixel(out,w+3,3,3,0,0,128,"BGRA coverage");
    pixel(out,w+3,w-4,3,0,0,0,"visible-region clip");
    // Premultiplied half-blue over opaque red, then RGBX with X=0 (must be opaque).
    visible = {0,0,w,h}; l.sourceCrop = {0,0,3,3}; l.blending = HWC_BLENDING_NONE;
    for (int i = 0; i < 5*3; ++i) { rgba[i*4] = 255; rgba[i*4+2] = 0; rgba[i*4+3] = 0; }
    if (!gpu.begin() || !gpu.draw(0,rgba.data(),3,3,5,HAL_PIXEL_FORMAT_RGBX_8888,l)) return 1;
    for (int i = 0; i < 5*3; ++i) { rgba[i*4] = 0; rgba[i*4+2] = 128; rgba[i*4+3] = 128; }
    l.blending = HWC_BLENDING_PREMULT;
    if (!gpu.draw(1,rgba.data(),3,3,5,HAL_PIXEL_FORMAT_RGBA_8888,l) || !gpu.readback(out.data(),w+3)) return 1;
    gpu.end();
    pixel(out,w+3,3,3,127,0,128,"premult/RGBX alpha");
    for (int y = 0; y < h; ++y) for (int x = w; x < w+3; ++x)
        if (out[y*(w+3)+x] != 0x1234) ++failures;
    printf("%s: upload, stride, eight transforms, NPOT, crop, clip, BGRA, RGBX, alpha, readback %dx%d (%d failures)\n",
           failures ? "FAIL" : "PASS",w,h,failures);
    return failures ? 1 : 0;
}
