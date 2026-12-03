/*
 * VdecWindow: Android native-window output for the stock Qualcomm video decoders (hero-art VIDEO-DEC.md).
 * See VdecWindow.h for what it does; the notes here are about how.
 *
 * Buffers. ACodec gives us its window buffers through useAndroidNativeBuffer (v1, which carries the
 * ANativeWindowBuffer with its stride; v2 is refused so OMXNodeInstance falls back to v1). Each gets a header of
 * ours (Client). The component's own output buffers (Inner) are allocated from it when the first window buffer
 * arrives and freed with the last one, so the component sees a normal AllocateBuffer port. An Inner buffer is
 *   - with the component (after FillThisBuffer),
 *   - idle with us (never given yet, or returned by a flush / port disable / stop), or
 *   - pending: holding a decoded frame that waits for a free Client buffer.
 * A Client buffer is free (ACodec gave it to us with FillThisBuffer) or with ACodec / the window.
 * A decoded frame is converted into a free Client buffer, which goes back to ACodec; the Inner buffer goes straight
 * back to the component. When a flush, port disable or the Idle state completes, the component has returned its
 * buffers; before the completion event is forwarded every free Client buffer is returned empty, as OMX requires.
 *
 * Conversion: YVU420 semi-planar (V first) in write-combined pmem -> RGB565 in the window buffer.
 *  - PPP (default; hero.vdec.ppp=0 turns it off): the MDP's PPP converts on its own (/dev/hero_ppp, as the camera
 *    viewfinder, CAMERA.md). Source: the frame's pmem fd and offset, from the component's Qualcomm platform private
 *    data (OMX_QCOM_PLATFORM_PRIVATE_PMEM_INFO: pmem_fd is a pointer to the component's VideoHeap, whose eclair
 *    MemoryHeapBase layout has mFD at +4, mSize at +8, mBase at +12 (vdec-t1b: fd -> /dev/pmem_adsp); offset is the
 *    frame's offset in that pmem buffer, the 2 MB arena base included. Read with process_vm_readv, so a wrong guess
 *    fails instead of crashing). Destination: the window buffer itself when gralloc gave a contiguous dma-buf, else a pmem
 *    RGB565 buffer that is then copied row by row. Any failure falls back to the CPU for good (logged once).
 *  - CPU: rows are first copied to cached memory (reading write-combined memory byte by byte is very slow on the
 *    ARM1136, CAMERA.md), then converted with BT.601 tables, two rows per chroma row.
 */
#define LOG_TAG "HeroVdecWin"
#include "VdecWindow.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>
#include <deque>
#include <vector>

#include <cutils/properties.h>
#include <log/log.h>
#include <media/hardware/HardwareAPI.h>
#include <system/graphics.h>
#include <system/window.h>
#include <ui/GraphicBufferMapper.h>
#include <ui/Rect.h>
#include <OMX_IVCommon.h>

#include "hero_ppp.h"

namespace android {

enum {
	IDX_ENABLE = OMX_IndexVendorStartUnused + 0x4801,
	IDX_USAGE,
	IDX_USE,
	IDX_DESCRIBE,
};

struct Client {
	OMX_BUFFERHEADERTYPE *h;
	sp<ANativeWindowBuffer> nb;
	bool free;
};

struct Inner {
	OMX_BUFFERHEADERTYPE *h;
	enum { WITH_COMPONENT, IDLE, PENDING } st;
};

struct VdecWindow {
	OMX_COMPONENTTYPE *inner;
	const char *name;
	vdw_fbd_fn fbd;
	void *ctx;
	pthread_mutex_t lock;
	bool native = false;
	bool returning = false;		/* a flush / disable / stop is under way: the component returns its buffers */
	OMX_U32 client_count = 0;	/* what ACodec set as nBufferCountActual */
	std::vector<Client> clients;
	std::vector<Inner> inners;
	std::deque<size_t> pending;	/* indexes into inners, decode order */
	/* the component's output geometry (from its port definition) */
	OMX_U32 w = 0, h = 0, stride = 0, slice = 0, size = 0, count = 0;
	uint8_t *rowbuf = nullptr;	/* cached copies of two Y rows and one VU row */
	unsigned frames = 0, dropped = 0, ppp_frames = 0;
	int64_t conv_us = 0;
	bool trace = false;
	/* the conversion thread */
	pthread_t worker;
	bool worker_started = false, quit = false, busy = false;
	pthread_cond_t cond;
	/* PPP (used by the conversion thread only) */
	int pppfd = -1;			/* -1: not (or no longer) used */
	bool ppp_direct_failed = false;
	int rgbfd = -1;			/* pmem RGB565 staging buffer for windows in ashmem */
	uint8_t *rgb = nullptr;
	size_t rgblen = 0;
};

/* the Qualcomm platform private list (eclair OMX_QCOMExtns.h) */
struct QcPmemInfo { OMX_U32 pmem_fd, offset; };
struct QcEntry { OMX_U32 type; OMX_PTR entry; };
struct QcList { OMX_U32 nEntries; QcEntry *entryList; };

static bool peek(const void *addr, void *out, size_t n)
{
	struct iovec l = { out, n }, r = { const_cast<void *>(addr), n };
	return process_vm_readv(getpid(), &l, 1, &r, 1, 0) == (ssize_t)n;
}

static bool is_pmem_fd(int fd)
{
	char path[48], link[64];
	snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	ssize_t k = readlink(path, link, sizeof(link) - 1);
	if (k <= 0)
		return false;
	link[k] = 0;
	return !strncmp(link, "/dev/pmem", 9);
}

/* the decoded frame's pmem fd and the byte offset of its first pixel in that fd's buffer */
static bool frame_pmem(OMX_BUFFERHEADERTYPE *ih, int *fd, uint32_t *off)
{
	QcList l;
	QcEntry e;
	QcPmemInfo pi;
	if (!ih->pPlatformPrivate || !peek(ih->pPlatformPrivate, &l, sizeof(l)) || l.nEntries < 1 || l.nEntries > 4 ||
	    !l.entryList || !peek(l.entryList, &e, sizeof(e)) || !e.entry || !peek(e.entry, &pi, sizeof(pi)))
		return false;
	if (pi.pmem_fd < 4096) {	/* a plain fd */
		if (!is_pmem_fd((int)pi.pmem_fd))
			return false;
		*fd = (int)pi.pmem_fd;
		*off = pi.offset + ih->nOffset;
		return true;
	}
	int32_t heap[4];		/* eclair MemoryHeapBase: vptr, mFD, mSize, mBase */
	if (!peek((void *)(uintptr_t)pi.pmem_fd, heap, sizeof(heap)) || !is_pmem_fd(heap[1]))
		return false;
	uintptr_t base = (uintptr_t)heap[3], p = (uintptr_t)(ih->pBuffer + ih->nOffset);
	if (p < base || p >= base + (uint32_t)heap[2])
		return false;	/* not this heap's frame: don't trust the offset */
	*fd = heap[1];
	*off = pi.offset + ih->nOffset;
	return true;
}

static void ppp_off(VdecWindow *w, const char *why)
{
	ALOGW("%s: PPP off (%s): CPU conversion from now on", w->name, why);
	if (w->pppfd >= 0)
		close(w->pppfd);
	w->pppfd = -1;
	if (w->rgb)
		munmap(w->rgb, w->rgblen);
	if (w->rgbfd >= 0)
		close(w->rgbfd);
	w->rgb = nullptr;
	w->rgbfd = -1;
}

static int ppp_blit(VdecWindow *w, int sfd, uint32_t soff, int dfd, int dpitch_px, int dh, int cw, int ch)
{
	struct hero_ppp_blit b;
	memset(&b, 0, sizeof(b));
	b.src.width = w->stride;
	b.src.height = w->slice;
	b.src.format = MDP_Y_CBCR_H2V2;	/* NV21 (V first) is the vendor's "CBCR" (CameraHal.cpp, ppptest) */
	b.src.offset = soff;
	b.src.fd = sfd;
	b.dst.width = dpitch_px;
	b.dst.height = dh;
	b.dst.format = MDP_RGB_565;
	b.dst.stride = dpitch_px * 2;
	b.dst.fd = dfd;
	b.src_rect.w = cw;
	b.src_rect.h = ch;
	b.dst_rect.w = cw;
	b.dst_rect.h = ch;
	return ioctl(w->pppfd, HERO_PPP_IOCTL_BLIT, &b) ? -errno : 0;
}

/* PPP conversion of a decoded frame into window buffer nb; true when done */
static bool convert_ppp(VdecWindow *w, OMX_BUFFERHEADERTYPE *ih, ANativeWindowBuffer *nb)
{
	int sfd;
	uint32_t soff;
	int cw = (int)w->w < nb->width ? (int)w->w : nb->width, ch = (int)w->h < nb->height ? (int)w->h : nb->height;
	cw &= ~1;
	ch &= ~1;
	if (!frame_pmem(ih, &sfd, &soff)) {
		ppp_off(w, "the decoder's frame pmem is unknown");
		return false;
	}
	const native_handle_t *hd = nb->handle;
	if (!w->ppp_direct_failed && hd && hd->numFds > 0) {
		if (!ppp_blit(w, sfd, soff, hd->data[0], nb->stride, nb->height, cw, ch))
			return true;
		w->ppp_direct_failed = true;	/* ashmem (gralloc.herohw3d keeps large opaque windows there) */
		ALOGI("%s: PPP into the window buffer refused: PPP into pmem + copy", w->name);
	}
	size_t need = (size_t)cw * ch * 2;
	if (w->rgblen < need) {
		if (w->rgb)
			munmap(w->rgb, w->rgblen);
		if (w->rgbfd >= 0)
			close(w->rgbfd);
		w->rgb = nullptr;
		w->rgblen = 0;
		w->rgbfd = open("/dev/pmem_adsp", O_RDWR);
		size_t len = (need + 4095) & ~4095u;
		void *m = w->rgbfd >= 0 ? mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, w->rgbfd, 0) : MAP_FAILED;
		if (m == MAP_FAILED) {
			ppp_off(w, "no pmem staging buffer");
			return false;
		}
		w->rgb = (uint8_t *)m;
		w->rgblen = len;
	}
	int rc = ppp_blit(w, sfd, soff, w->rgbfd, cw, ch, cw, ch);
	if (rc) {
		ppp_off(w, strerror(-rc));
		return false;
	}
	void *vaddr = nullptr;
	if (GraphicBufferMapper::get().lock(nb->handle, GRALLOC_USAGE_SW_WRITE_OFTEN, Rect(nb->width, nb->height),
					    &vaddr))
		return false;
	for (int r = 0; r < ch; r++)
		memcpy((uint8_t *)vaddr + (size_t)r * nb->stride * 2, w->rgb + (size_t)r * cw * 2, cw * 2);
	GraphicBufferMapper::get().unlock(nb->handle);
	return true;
}

/* ---------------- BT.601 limited range -> RGB565 ---------------- */
static int tY[256], tRV[256], tGU[256], tGV[256], tBU[256];
static uint8_t clip[1024];
static pthread_once_t tables_once = PTHREAD_ONCE_INIT;

static void tables(void)
{
	for (int i = 0; i < 256; i++) {
		tY[i] = 298 * (i - 16) + 128;
		tRV[i] = 409 * (i - 128);
		tGU[i] = -100 * (i - 128);
		tGV[i] = -208 * (i - 128);
		tBU[i] = 516 * (i - 128);
	}
	for (int i = 0; i < 1024; i++) {
		int v = i - 384;
		clip[i] = v < 0 ? 0 : v > 255 ? 255 : v;
	}
}

static inline uint16_t px(int y, int r, int g, int b)
{
	return (uint16_t)((clip[((y + r) >> 8) + 384] >> 3) << 11 | (clip[((y + g) >> 8) + 384] >> 2) << 5 |
			  (clip[((y + b) >> 8) + 384] >> 3));
}

static void convert(VdecWindow *w, const uint8_t *src, uint16_t *dst, int dstride, int dw, int dh)
{
	int cw = (int)w->w < dw ? (int)w->w : dw, ch = (int)w->h < dh ? (int)w->h : dh;
	const uint8_t *vu0 = src + w->stride * w->slice;
	uint8_t *y0 = w->rowbuf, *y1 = w->rowbuf + w->stride, *vu = w->rowbuf + 2 * w->stride;

	for (int r = 0; r + 1 < ch; r += 2) {
		memcpy(y0, src + r * w->stride, cw);
		memcpy(y1, src + (r + 1) * w->stride, cw);
		memcpy(vu, vu0 + (r / 2) * w->stride, cw);
		uint16_t *d0 = dst + r * dstride, *d1 = d0 + dstride;
		for (int c = 0; c + 1 < cw; c += 2) {
			int v = vu[c], u = vu[c + 1];
			int rr = tRV[v], gg = tGU[u] + tGV[v], bb = tBU[u];
			d0[c] = px(tY[y0[c]], rr, gg, bb);
			d0[c + 1] = px(tY[y0[c + 1]], rr, gg, bb);
			d1[c] = px(tY[y1[c]], rr, gg, bb);
			d1[c + 1] = px(tY[y1[c + 1]], rr, gg, bb);
		}
	}
}

static int64_t now_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

/* the component's output port definition -> geometry */
static OMX_ERRORTYPE read_port(VdecWindow *w, OMX_PARAM_PORTDEFINITIONTYPE *def)
{
	memset(def, 0, sizeof(*def));
	def->nSize = sizeof(*def);
	def->nVersion.s.nVersionMajor = 1;
	def->nVersion.s.nVersionMinor = 1;
	def->nPortIndex = 1;
	OMX_ERRORTYPE r = w->inner->GetParameter(w->inner, OMX_IndexParamPortDefinition, def);
	if (r == OMX_ErrorNone) {
		w->w = def->format.video.nFrameWidth;
		w->h = def->format.video.nFrameHeight;
		w->stride = def->format.video.nStride > 0 ? def->format.video.nStride : w->w;
		w->slice = def->format.video.nSliceHeight ? def->format.video.nSliceHeight : w->h;
		w->size = def->nBufferSize;
		w->count = def->nBufferCountActual;
	}
	return r;
}

VdecWindow *vdw_create(OMX_COMPONENTTYPE *inner, const char *name, vdw_fbd_fn fbd, void *ctx)
{
	pthread_once(&tables_once, tables);
	VdecWindow *w = new VdecWindow;
	w->inner = inner;
	w->name = name;
	w->fbd = fbd;
	w->ctx = ctx;
	pthread_mutex_init(&w->lock, nullptr);
	pthread_cond_init(&w->cond, nullptr);
	w->trace = property_get_bool("hero.omx.trace", false);
	if (property_get_bool("hero.vdec.ppp", true)) {
		w->pppfd = open("/dev/hero_ppp", O_RDWR);
		if (w->pppfd < 0)
			ALOGI("%s: /dev/hero_ppp: %s: CPU conversion", name, strerror(errno));
	}
	return w;
}

void vdw_destroy(VdecWindow *w)
{
	if (!w)
		return;
	if (w->worker_started) {
		pthread_mutex_lock(&w->lock);
		w->quit = true;
		pthread_cond_broadcast(&w->cond);
		pthread_mutex_unlock(&w->lock);
		pthread_join(w->worker, nullptr);
	}
	if (w->frames)
		ALOGI("%s: %u frames to the window (%u by the PPP), %u dropped, conversion %lld us/frame", w->name,
		      w->frames, w->ppp_frames, w->dropped, (long long)(w->conv_us / w->frames));
	if (w->pppfd >= 0)
		close(w->pppfd);
	if (w->rgb)
		munmap(w->rgb, w->rgblen);
	if (w->rgbfd >= 0)
		close(w->rgbfd);
	for (Client &c : w->clients)
		free(c.h);
	free(w->rowbuf);
	pthread_cond_destroy(&w->cond);
	pthread_mutex_destroy(&w->lock);
	delete w;
}

bool vdw_get_extension_index(VdecWindow *w, OMX_STRING name, OMX_INDEXTYPE *i, OMX_ERRORTYPE *r)
{
	static const struct { const char *n; int idx; } ext[] = {
		{ "OMX.google.android.index.enableAndroidNativeBuffers", IDX_ENABLE },
		{ "OMX.google.android.index.getAndroidNativeBufferUsage", IDX_USAGE },
		{ "OMX.google.android.index.useAndroidNativeBuffer", IDX_USE },
		{ "OMX.google.android.index.describeColorFormat", IDX_DESCRIBE },
	};
	for (auto &e : ext)
		if (!strcmp(name, e.n)) {
			*i = (OMX_INDEXTYPE)e.idx;
			*r = OMX_ErrorNone;
			return true;
		}
	if (!strcmp(name, "OMX.google.android.index.useAndroidNativeBuffer2")) {
		*r = OMX_ErrorUnsupportedIndex;	/* v1 carries the window buffer's stride */
		return true;
	}
	return false;
}

/* The components report OMX_COLOR_FormatYUV420Planar on the output port, but the frames are YVU420 semi-planar
 * (NV21; vdec-t1b: bit-exact against FFmpeg's NV21 decode). Android sees OMX_QCOM_COLOR_FormatYVU420SemiPlanar,
 * which its ColorConverter / SoftwareRenderer handle; the component gets its own value back. */
static void fix_color_out(OMX_COLOR_FORMATTYPE *c)
{
	if (*c == OMX_COLOR_FormatYUV420Planar)
		*c = (OMX_COLOR_FORMATTYPE)OMX_QCOM_COLOR_FormatYVU420SemiPlanar;
}

static void fix_color_in(OMX_COLOR_FORMATTYPE *c)
{
	if (*c == (OMX_COLOR_FORMATTYPE)OMX_QCOM_COLOR_FormatYVU420SemiPlanar)
		*c = OMX_COLOR_FormatYUV420Planar;
}

/* Byte-buffer clients (MediaCodec without a Surface) only take a standard or a describable ("flexible") YUV 4:2:0
 * format (ACodec::setSupportedOutputFormat, vdec-t4: configureCodec failed with UNKNOWN_ERROR otherwise). NV21:
 * the Y plane, then V and U interleaved. Other formats are reported unknown (ACodec then uses its own rules). */
static void describe(DescribeColorFormatParams *d)
{
	MediaImage &m = d->sMediaImage;
	memset(&m, 0, sizeof(m));
	if (d->eColorFormat != (OMX_COLOR_FORMATTYPE)OMX_QCOM_COLOR_FormatYVU420SemiPlanar || d->bUsingNativeBuffers)
		return;	/* MEDIA_IMAGE_TYPE_UNKNOWN */
	uint32_t stride = d->nStride ? d->nStride : d->nFrameWidth;
	uint32_t slice = d->nSliceHeight ? d->nSliceHeight : d->nFrameHeight;
	m.mType = MediaImage::MEDIA_IMAGE_TYPE_YUV;
	m.mNumPlanes = 3;
	m.mWidth = d->nFrameWidth;
	m.mHeight = d->nFrameHeight;
	m.mBitDepth = 8;
	m.mPlane[MediaImage::Y] = { 0, 1, stride, 1, 1 };
	m.mPlane[MediaImage::V] = { stride * slice, 2, stride, 2, 2 };
	m.mPlane[MediaImage::U] = { stride * slice + 1, 2, stride, 2, 2 };
}

bool vdw_get_parameter(VdecWindow *w, OMX_INDEXTYPE i, OMX_PTR p, OMX_ERRORTYPE *r)
{
	if ((int)i == IDX_DESCRIBE) {
		describe((DescribeColorFormatParams *)p);
		*r = OMX_ErrorNone;
		return true;
	}
	if (i == OMX_IndexParamVideoPortFormat && ((OMX_VIDEO_PARAM_PORTFORMATTYPE *)p)->nPortIndex == 1) {
		*r = w->inner->GetParameter(w->inner, i, p);
		if (*r == OMX_ErrorNone)
			fix_color_out(&((OMX_VIDEO_PARAM_PORTFORMATTYPE *)p)->eColorFormat);
		return true;
	}
	if (i == OMX_IndexParamPortDefinition && !w->native && ((OMX_PARAM_PORTDEFINITIONTYPE *)p)->nPortIndex == 1) {
		*r = w->inner->GetParameter(w->inner, i, p);
		if (*r == OMX_ErrorNone)
			fix_color_out(&((OMX_PARAM_PORTDEFINITIONTYPE *)p)->format.video.eColorFormat);
		return true;
	}
	if ((int)i == IDX_USAGE) {
		GetAndroidNativeBufferUsageParams *u = (GetAndroidNativeBufferUsageParams *)p;
		u->nUsage = GRALLOC_USAGE_SW_WRITE_OFTEN;
		*r = OMX_ErrorNone;
		return true;
	}
	if (i != OMX_IndexParamPortDefinition || !w->native)
		return false;
	OMX_PARAM_PORTDEFINITIONTYPE *def = (OMX_PARAM_PORTDEFINITIONTYPE *)p;
	if (def->nPortIndex != 1)
		return false;
	*r = w->inner->GetParameter(w->inner, i, p);
	if (*r != OMX_ErrorNone)
		return true;
	/* what the window is set up from: ACodec passes eColorFormat on as the HAL pixel format */
	def->format.video.eColorFormat = (OMX_COLOR_FORMATTYPE)HAL_PIXEL_FORMAT_RGB_565;
	def->format.video.nStride = def->format.video.nFrameWidth;
	def->format.video.nSliceHeight = def->format.video.nFrameHeight;
	if (w->client_count)
		def->nBufferCountActual = w->client_count;
	return true;
}

bool vdw_set_parameter(VdecWindow *w, OMX_INDEXTYPE i, OMX_PTR p, OMX_ERRORTYPE *r)
{
	if ((int)i == IDX_ENABLE) {
		EnableAndroidNativeBuffersParams *e = (EnableAndroidNativeBuffersParams *)p;
		if (e->nPortIndex != 1) {
			*r = OMX_ErrorBadPortIndex;
			return true;
		}
		pthread_mutex_lock(&w->lock);
		w->native = e->enable == OMX_TRUE;
		pthread_mutex_unlock(&w->lock);
		ALOGI("%s: native window buffers %s", w->name, w->native ? "on" : "off");
		*r = OMX_ErrorNone;
		return true;
	}
	if ((int)i == IDX_USE) {
		UseAndroidNativeBufferParams *u = (UseAndroidNativeBufferParams *)p;
		if (u->nPortIndex != 1 || !w->native || u->nativeBuffer == NULL) {
			*r = OMX_ErrorBadParameter;
			return true;
		}
		pthread_mutex_lock(&w->lock);
		if (w->inners.empty()) {
			/* the component's own buffers, with the first window buffer */
			OMX_PARAM_PORTDEFINITIONTYPE def;
			*r = read_port(w, &def);
			for (OMX_U32 k = 0; *r == OMX_ErrorNone && k < w->count; k++) {
				OMX_BUFFERHEADERTYPE *ih = nullptr;
				*r = w->inner->AllocateBuffer(w->inner, &ih, 1, nullptr, w->size);
				if (*r == OMX_ErrorNone)
					w->inners.push_back({ ih, Inner::IDLE });
			}
			if (*r != OMX_ErrorNone) {
				ALOGE("%s: allocating the decoder's output buffers: 0x%x", w->name, *r);
				pthread_mutex_unlock(&w->lock);
				return true;
			}
			free(w->rowbuf);
			w->rowbuf = (uint8_t *)malloc(3 * w->stride);
			ALOGI("%s: decoder output %ux%u (stride %u, slice %u), %zu buffers of %u B", w->name, w->w, w->h,
			      w->stride, w->slice, w->inners.size(), w->size);
		}
		OMX_BUFFERHEADERTYPE *h = (OMX_BUFFERHEADERTYPE *)calloc(1, sizeof(*h));
		h->nSize = sizeof(*h);
		h->nVersion = u->nVersion;
		h->pBuffer = (OMX_U8 *)u->nativeBuffer->handle;
		h->nAllocLen = w->size;
		h->pAppPrivate = u->pAppPrivate;
		h->nOutputPortIndex = 1;
		h->nInputPortIndex = 0;
		w->clients.push_back({ h, u->nativeBuffer, false });
		*u->bufferHeader = h;
		if (w->trace)
			ALOGI("%s: window buffer %p: %dx%d stride %d format %d", w->name, h, u->nativeBuffer->width,
			      u->nativeBuffer->height, u->nativeBuffer->stride, u->nativeBuffer->format);
		pthread_mutex_unlock(&w->lock);
		*r = OMX_ErrorNone;
		return true;
	}
	if (i == OMX_IndexParamVideoPortFormat && ((OMX_VIDEO_PARAM_PORTFORMATTYPE *)p)->nPortIndex == 1) {
		OMX_VIDEO_PARAM_PORTFORMATTYPE f = *(OMX_VIDEO_PARAM_PORTFORMATTYPE *)p;
		fix_color_in(&f.eColorFormat);
		*r = w->inner->SetParameter(w->inner, i, &f);
		if (*r == OMX_ErrorUnsupportedIndex) {
			/* no setter (as the encoder): fine when it is what the port has */
			OMX_PARAM_PORTDEFINITIONTYPE def;
			*r = read_port(w, &def);
			if (*r == OMX_ErrorNone && def.format.video.eColorFormat != f.eColorFormat)
				*r = OMX_ErrorUnsupportedSetting;
		}
		return true;
	}
	if (i == OMX_IndexParamPortDefinition && !w->native && ((OMX_PARAM_PORTDEFINITIONTYPE *)p)->nPortIndex == 1) {
		OMX_PARAM_PORTDEFINITIONTYPE def = *(OMX_PARAM_PORTDEFINITIONTYPE *)p;
		fix_color_in(&def.format.video.eColorFormat);
		*r = w->inner->SetParameter(w->inner, i, &def);
		return true;
	}
	if (i == OMX_IndexParamPortDefinition && w->native) {
		OMX_PARAM_PORTDEFINITIONTYPE def = *(OMX_PARAM_PORTDEFINITIONTYPE *)p;
		if (def.nPortIndex != 1)
			return false;
		/* ACodec sizes the window's buffer count here; the component keeps its own */
		OMX_PARAM_PORTDEFINITIONTYPE cur;
		*r = read_port(w, &cur);
		if (*r != OMX_ErrorNone)
			return true;
		w->client_count = def.nBufferCountActual;
		def.nBufferCountActual = cur.nBufferCountActual;
		def.format.video.eColorFormat = cur.format.video.eColorFormat;
		def.format.video.nStride = cur.format.video.nStride;
		def.format.video.nSliceHeight = cur.format.video.nSliceHeight;
		*r = w->inner->SetParameter(w->inner, OMX_IndexParamPortDefinition, &def);
		if (*r != OMX_ErrorNone)
			ALOGW("%s: output port definition not taken (0x%x): keeping the decoder's", w->name, *r);
		*r = OMX_ErrorNone;
		return true;
	}
	return false;
}

void vdw_send_command(VdecWindow *w, OMX_COMMANDTYPE cmd, OMX_U32 param)
{
	pthread_mutex_lock(&w->lock);
	if ((cmd == OMX_CommandFlush || cmd == OMX_CommandPortDisable) && (param == 1 || param == OMX_ALL))
		w->returning = true;
	if (cmd == OMX_CommandStateSet && (param == OMX_StateIdle || param == OMX_StateLoaded))
		w->returning = true;
	pthread_mutex_unlock(&w->lock);
}

static Client *client_of(VdecWindow *w, OMX_BUFFERHEADERTYPE *b)
{
	for (Client &c : w->clients)
		if (c.h == b)
			return &c;
	return nullptr;
}

bool vdw_free_buffer(VdecWindow *w, OMX_U32 port, OMX_BUFFERHEADERTYPE *b, OMX_ERRORTYPE *r)
{
	if (port != 1)
		return false;
	pthread_mutex_lock(&w->lock);
	while (w->busy)		/* a conversion in flight still uses a decoder buffer and a window buffer */
		pthread_cond_wait(&w->cond, &w->lock);
	size_t k;
	for (k = 0; k < w->clients.size() && w->clients[k].h != b; k++)
		;
	if (k == w->clients.size()) {
		pthread_mutex_unlock(&w->lock);
		return false;	/* not ours: a byte-buffer mode buffer of the component */
	}
	free(b);
	w->clients.erase(w->clients.begin() + k);
	*r = OMX_ErrorNone;
	if (w->clients.empty()) {
		for (Inner &in : w->inners) {
			OMX_ERRORTYPE e = w->inner->FreeBuffer(w->inner, 1, in.h);
			if (e != OMX_ErrorNone)
				ALOGW("%s: FreeBuffer of a decoder buffer: 0x%x", w->name, e);
		}
		w->inners.clear();
		w->pending.clear();
		w->client_count = 0;
	}
	pthread_mutex_unlock(&w->lock);
	return true;
}

/* one decoded frame into one window buffer (worker thread, without the lock) */
static void convert_one(VdecWindow *w, OMX_BUFFERHEADERTYPE *ih, OMX_BUFFERHEADERTYPE *ch, ANativeWindowBuffer *nb)
{
	ch->nFlags = ih->nFlags;
	ch->nTimeStamp = ih->nTimeStamp;
	ch->nOffset = 0;
	ch->nFilledLen = 0;
	if (ih->nFilledLen && nb->format == HAL_PIXEL_FORMAT_RGB_565 && w->pppfd >= 0) {
		int64_t t0 = now_us();
		if (convert_ppp(w, ih, nb)) {
			ch->nFilledLen = ch->nAllocLen;
			w->conv_us += now_us() - t0;
			w->frames++;
			w->ppp_frames++;
		}
	}
	if (ih->nFilledLen && !ch->nFilledLen) {
		void *vaddr = nullptr;
		int64_t t0 = now_us();
		if (nb->format == HAL_PIXEL_FORMAT_RGB_565 &&
		    GraphicBufferMapper::get().lock(nb->handle, GRALLOC_USAGE_SW_WRITE_OFTEN,
						    Rect(nb->width, nb->height), &vaddr) == 0) {
			convert(w, ih->pBuffer + ih->nOffset, (uint16_t *)vaddr, nb->stride, nb->width, nb->height);
			GraphicBufferMapper::get().unlock(nb->handle);
			ch->nFilledLen = ch->nAllocLen;
			w->conv_us += now_us() - t0;
			w->frames++;
		} else {
			w->dropped++;
			ALOGE_IF(w->dropped < 5, "%s: window buffer not lockable as RGB565 (format %d)", w->name,
				 nb->format);
		}
	}
	if (w->trace)
		ALOGI("%s: frame -> window buffer %p (%u B decoded, flags 0x%x, ts %lld)", w->name, ch, ih->nFilledLen,
		      ih->nFlags, (long long)ih->nTimeStamp);
}

static Client *free_client(VdecWindow *w)
{
	for (Client &x : w->clients)
		if (x.free)
			return &x;
	return nullptr;
}

/* The conversion thread: pairs the oldest decoded frame with a free window buffer, converts, gives the decoder its
 * buffer back and Android the window buffer. Converting here (not in the component's FillBufferDone callback)
 * lets the ADSP decode the next frame meanwhile (vdec-t4: 22.7 ms per 480x320 frame in the callback held the
 * decoder to 17 fps). A flush / disable / stop that completes meanwhile is fine: ACodec takes buffers coming back
 * after the completion event, and a decoder buffer is only handed back while the port is not returning. */
static void *worker_main(void *arg)
{
	VdecWindow *w = (VdecWindow *)arg;
	pthread_mutex_lock(&w->lock);
	for (;;) {
		while (!w->quit && (w->returning || w->pending.empty() || !free_client(w)))
			pthread_cond_wait(&w->cond, &w->lock);
		if (w->quit)
			break;
		Client *c = free_client(w);
		size_t k = w->pending.front();
		w->pending.pop_front();
		OMX_BUFFERHEADERTYPE *ih = w->inners[k].h, *ch = c->h;
		c->free = false;
		w->inners[k].st = Inner::WITH_COMPONENT;
		sp<ANativeWindowBuffer> nb = c->nb;
		w->busy = true;
		pthread_mutex_unlock(&w->lock);

		convert_one(w, ih, ch, nb.get());
		ih->nFilledLen = 0;
		ih->nFlags = 0;

		pthread_mutex_lock(&w->lock);
		bool give_back = !w->returning;
		if (!give_back)
			w->inners[k].st = Inner::IDLE;
		w->busy = false;
		pthread_cond_broadcast(&w->cond);	/* vdw_free_buffer may be waiting */
		pthread_mutex_unlock(&w->lock);
		if (give_back) {
			OMX_ERRORTYPE e = w->inner->FillThisBuffer(w->inner, ih);
			if (e != OMX_ErrorNone)
				ALOGE("%s: FillThisBuffer to the decoder: 0x%x", w->name, e);
		}
		w->fbd(w->ctx, ch);
		pthread_mutex_lock(&w->lock);
	}
	pthread_mutex_unlock(&w->lock);
	return nullptr;
}

static void kick(VdecWindow *w)
{
	if (!w->worker_started) {
		w->worker_started = pthread_create(&w->worker, nullptr, worker_main, w) == 0;
		if (!w->worker_started)
			ALOGE("%s: no conversion thread", w->name);
	}
	pthread_cond_broadcast(&w->cond);
}

bool vdw_fill_this_buffer(VdecWindow *w, OMX_BUFFERHEADERTYPE *b, OMX_ERRORTYPE *r)
{
	pthread_mutex_lock(&w->lock);
	Client *c = client_of(w, b);
	if (!c) {
		pthread_mutex_unlock(&w->lock);
		return false;
	}
	c->free = true;
	*r = OMX_ErrorNone;
	/* executing again after a start / flush / port enable: the component gets its idle buffers back */
	w->returning = false;
	std::vector<OMX_BUFFERHEADERTYPE *> give;
	for (Inner &in : w->inners)
		if (in.st == Inner::IDLE) {
			in.st = Inner::WITH_COMPONENT;
			give.push_back(in.h);
		}
	if (!give.empty()) {
		pthread_mutex_unlock(&w->lock);
		for (OMX_BUFFERHEADERTYPE *ih : give) {
			ih->nFilledLen = 0;
			ih->nFlags = 0;
			OMX_ERRORTYPE e = w->inner->FillThisBuffer(w->inner, ih);
			if (e != OMX_ErrorNone)
				ALOGE("%s: FillThisBuffer to the decoder: 0x%x", w->name, e);
		}
		pthread_mutex_lock(&w->lock);
	}
	kick(w);
	pthread_mutex_unlock(&w->lock);
	return true;
}

bool vdw_inner_fbd(VdecWindow *w, OMX_BUFFERHEADERTYPE *b)
{
	pthread_mutex_lock(&w->lock);
	if (!w->native || w->clients.empty()) {
		pthread_mutex_unlock(&w->lock);
		return false;
	}
	size_t k;
	for (k = 0; k < w->inners.size() && w->inners[k].h != b; k++)
		;
	if (k == w->inners.size()) {
		pthread_mutex_unlock(&w->lock);
		ALOGE("%s: FillBufferDone for an unknown decoder buffer %p", w->name, b);
		return true;
	}
	if (w->returning || (!b->nFilledLen && !(b->nFlags & OMX_BUFFERFLAG_EOS))) {
		w->inners[k].st = Inner::IDLE;
	} else {
		w->inners[k].st = Inner::PENDING;
		w->pending.push_back(k);
		kick(w);
	}
	pthread_mutex_unlock(&w->lock);
	return true;
}

void vdw_inner_event(VdecWindow *w, OMX_EVENTTYPE ev, OMX_U32 d1, OMX_U32 d2)
{
	if (ev != OMX_EventCmdComplete)
		return;
	bool done = ((d1 == OMX_CommandFlush || d1 == OMX_CommandPortDisable) && (d2 == 1 || d2 == OMX_ALL)) ||
		    (d1 == OMX_CommandStateSet && (d2 == OMX_StateIdle || d2 == OMX_StateLoaded));
	if (!done)
		return;
	pthread_mutex_lock(&w->lock);
	std::vector<OMX_BUFFERHEADERTYPE *> back;
	for (Client &c : w->clients)
		if (c.free) {
			c.free = false;
			c.h->nFilledLen = 0;
			c.h->nFlags = 0;
			back.push_back(c.h);
		}
	for (size_t k : w->pending)
		w->inners[k].st = Inner::IDLE;
	w->pending.clear();
	pthread_mutex_unlock(&w->lock);
	for (OMX_BUFFERHEADERTYPE *h : back)
		w->fbd(w->ctx, h);
}

}  // namespace android
