/*
 * VdecWindow: Android native-window output for the stock Qualcomm video decoders (hero-art VIDEO-DEC.md).
 *
 * Nougat's ACodec renders a non-Google decoder into a Surface only through gralloc buffers on the output port
 * (enableAndroidNativeBuffers / useAndroidNativeBuffer); the 2009 components only know their own pmem buffers. This
 * adapter sits in the plugin's shim for decoders: when native buffers are enabled it gives ACodec its own buffer
 * headers for the window's buffers, keeps the component's output buffers to itself, and converts each decoded frame
 * (OMX_QCOM_COLOR_FormatYVU420SemiPlanar in pmem) into a free window buffer (RGB565) before handing that one back.
 * Without native buffers (MediaCodec to ByteBuffers) it stays out of the way.
 *
 * Every hook returns true when it handled the call (result in *r), false to let the shim forward it unchanged.
 */
#ifndef HERO_VDEC_WINDOW_H
#define HERO_VDEC_WINDOW_H
#include <OMX_Component.h>

namespace android {

struct VdecWindow;

/* fbd(ctx, header): give a client output buffer back to Android (the shim's FillBufferDone to the client) */
typedef OMX_ERRORTYPE (*vdw_fbd_fn)(void *ctx, OMX_BUFFERHEADERTYPE *b);

VdecWindow *vdw_create(OMX_COMPONENTTYPE *inner, const char *name, vdw_fbd_fn fbd, void *ctx);
void vdw_destroy(VdecWindow *w);

bool vdw_get_extension_index(VdecWindow *w, OMX_STRING name, OMX_INDEXTYPE *i, OMX_ERRORTYPE *r);
bool vdw_get_parameter(VdecWindow *w, OMX_INDEXTYPE i, OMX_PTR p, OMX_ERRORTYPE *r);
bool vdw_set_parameter(VdecWindow *w, OMX_INDEXTYPE i, OMX_PTR p, OMX_ERRORTYPE *r);
/* before SendCommand is forwarded (flush, port disable and Idle make the component return its buffers) */
void vdw_send_command(VdecWindow *w, OMX_COMMANDTYPE cmd, OMX_U32 param);
bool vdw_free_buffer(VdecWindow *w, OMX_U32 port, OMX_BUFFERHEADERTYPE *b, OMX_ERRORTYPE *r);
bool vdw_fill_this_buffer(VdecWindow *w, OMX_BUFFERHEADERTYPE *b, OMX_ERRORTYPE *r);
/* the component's FillBufferDone: true = consumed here (not forwarded) */
bool vdw_inner_fbd(VdecWindow *w, OMX_BUFFERHEADERTYPE *b);
/* the component's events, before they are forwarded (a finished flush/disable/Idle returns our client buffers) */
void vdw_inner_event(VdecWindow *w, OMX_EVENTTYPE ev, OMX_U32 d1, OMX_U32 d2);

}  // namespace android
#endif
