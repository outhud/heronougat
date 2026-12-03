/*
 * camera.hero - HTC Hero camera HAL for Android 7.1 (hero-art stage 15, Cam4; CAMERA.md)
 *
 * HAL1 (camera device API 1.0, module API 1.0) on top of HTC's closed liboemcamera.so (Android 2.1), which drives
 * the MT9P012 and the MSM7200A VFE in the modem's ADSP through the kernel's /dev/msm_camera nodes. The call sequence
 * is the Eclair "libcamera2" QualcommCameraHardware's (CyanogenMod android_vendor_qcom_android-open, eclair), with
 * this blob's own control command numbers (decoded from its config_proc_ctrl_command jump table) and as tested
 * step by step with stage6/tests/cam3/herocam.c (s15-c3*).
 *
 * The blob is an un-prelinked copy (stage6/tools/unprelink.py) at /system/lib/liboemcamera.so (hero.camera.lib
 * overrides); it is never part of the build or of git.
 *
 * Preview: 4 NV21 buffers in /dev/pmem_adsp, filled by the VFE; each frame is converted to RGB565 (on the MDP's PPP
 * via /dev/hero_ppp, scaled to the screen; else on the CPU) into the preview
 * window (our gralloc has no YUV formats) and, when the app asked for it, copied out as CAMERA_MSG_PREVIEW_FRAME.
 * Pictures: the main image in /dev/pmem_camera and a 512x384 thumbnail in /dev/pmem_adsp, then the blob's JPEG
 * JPEG: the blob's encoder on the ADSP's JPEG task when /dev/adsp/JPEGTASK is there (kernel hero_adspdev), else
 * libjpeg-turbo here (the blob's software encoder is ARMv7 NEON). No autofocus (the actuator does not answer on this phone, CAMERA.md), no flash
 * (the Hero has none), no zoom.
 * Video recording (VIDEO-ENC.md): the preview runs at the video size (352x288 or 176x144, set by the recorder through
 * the preview size) and each preview frame is also copied into one of NREC slots of a camera memory and handed out
 * as CAMERA_MSG_VIDEO_FRAME (data_timestamp callback, YUV420SP) until the recorder releases it; a frame that finds
 * no free slot is dropped. The encoder (the ADSP's, through libstagefrighthw) copies it into its own pmem buffer.
 */
#define LOG_TAG "camera.hero"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <dlfcn.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <vector>

#include <cutils/log.h>
#include <cutils/properties.h>
#include <hardware/camera.h>
#include <hardware/gralloc.h>
#include <system/window.h>
#include <camera/CameraParameters.h>
extern "C" {
#include <jpeglib.h>
}

#include "msm_camera_uapi.h"
#include "hero_ppp.h"	/* kernel/pending-cam/0004: /dev/hero_ppp */

using android::CameraParameters;
using android::String8;

/* this blob's control commands (CAMERA.md) */
#define CAM_CTRL_SUCCESS		1
#define CAMERA_SET_PARM_DIMENSION	1
#define CAMERA_SET_PARM_WB		14
#define CAMERA_SET_PARM_EFFECT		15
#define CAMERA_SET_PARM_ANTIBANDING	21
#define CAMERA_STOP_PREVIEW		38
#define CAMERA_START_PREVIEW		39
#define CAMERA_START_SNAPSHOT		40
#define CAMERA_STOP_SNAPSHOT		42
#define CAMERA_EXIT			43
#define CAMERA_PREPARE_SNAPSHOT		54
#define JPEG_EVENT_DONE			0

typedef struct {
	unsigned int in1_w, in1_h, out1_w, out1_h, in2_w, in2_h, out2_w, out2_h;
	uint8_t update_flag;
} common_crop_t;

typedef struct {
	unsigned short picture_width, picture_height, display_width, display_height;
	unsigned short filler, filler2, ui_thumbnail_height, ui_thumbnail_width;
	unsigned short filler3, filler4, filler5, filler6, filler7, filler8;
} cam_ctrl_dimension_t;

struct camera_size_type { int width, height; };
typedef uint8_t jpeg_event_t;

#define NBUF		4
#define NREC		6	/* video frames the recorder may hold at once */
#define THUMB_W		512
#define THUMB_H		384

/* ------------------------------------------------------------------------------------------------------------ */

struct Blob {
	void *lib;
	int (*launch_cam_conf_thread)(void);
	int (*release_cam_conf_thread)(void);
	void *(*cam_frame)(void *);
	int (*camframe_terminate)(void);
	const struct camera_size_type *(*snapshot_sizes)(int *len);
	bool (*jpeg_encoder_init)(void);
	void (*jpeg_encoder_join)(void);
	bool (*jpeg_encoder_encode)(const cam_ctrl_dimension_t *, const uint8_t *, int, const uint8_t *, int,
				    common_crop_t *);
	int8_t (*jpeg_set_main_quality)(uint32_t);
	int8_t (*jpeg_set_thumb_quality)(uint32_t);
	int8_t (*jpeg_set_rotation)(uint32_t);
	void (**camframe_cb)(struct msm_frame *);
	void (**jpegfrag_cb)(uint8_t *, uint32_t);
	void (**jpeg_cb)(jpeg_event_t);
	void (**shutter_cb)(common_crop_t *);
};

struct PmemPool {
	int fd = -1;
	uint8_t *base = nullptr;
	size_t len = 0;
};

struct HeroCamera {
	camera_device_t dev;
	Blob b;
	int camfd = -1;
	pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;	/* API calls */
	pthread_mutex_t plock = PTHREAD_MUTEX_INITIALIZER;	/* preview window, callbacks (frame thread) */
	CameraParameters params;
	preview_stream_ops *window = nullptr;
	camera_notify_callback notify_cb = nullptr;
	camera_data_callback data_cb = nullptr;
	camera_data_timestamp_callback data_ts_cb = nullptr;
	camera_request_memory get_memory = nullptr;
	void *user = nullptr;
	int32_t msgs = 0;
	const gralloc_module_t *gralloc = nullptr;
	/* preview */
	bool previewing = false;
	unsigned cvt_frames = 0;	/* preview frames converted since the last log line */
	double cvt_s = 0;		/* their NV21 -> RGB565 time */
	int cvt_mode = 0;		/* of the last frame: CVT_CPU, CVT_PPP (into the window buffer), CVT_PPP_COPY */
	/* the MDP's PPP blit engine (/dev/hero_ppp): NV21 -> RGB565 without the CPU touching the pixels; straight into
	 * the window buffer when gralloc gave a contiguous dma-buf, else into rgb (pmem) and a row copy from there */
	int pppfd = -1;
	bool ppp_direct_failed = false;
	PmemPool rgb;
	volatile bool frames_on = false;
	volatile int frame_thread_running = 0;
	int pw = 480, ph = 320;
	int ww = 480, wh = 320;		/* window buffers: the preview size, or scaled to the screen by the PPP */
	size_t pbufsz = 0;
	PmemPool ppool;
	struct msm_frame frames[NBUF];
	cam_ctrl_dimension_t dim;
	/* pictures */
	pthread_t snap_thread;
	volatile bool snapping = false;
	std::vector<uint8_t> jpeg;
	volatile bool jpeg_done = false;
	pthread_mutex_t jlock = PTHREAD_MUTEX_INITIALIZER;
	pthread_cond_t jcond = PTHREAD_COND_INITIALIZER;
	String8 picture_sizes;
	/* recording */
	volatile bool recording = false;
	camera_memory_t *rec_mem = nullptr;
	size_t rec_sz = 0;
	bool rec_busy[NREC] = {};
	unsigned rec_frames = 0, rec_dropped = 0;
	/* rec_mem/rec_busy are guarded by rlock, not plock: the video callback must run without the HAL's locks held
	 * (it takes CameraClient's lock, which releaseRecordingFrame holds while it calls into the HAL: a deadlock after
	 * three frames in venc-k9); rec_cb counts callbacks in flight, so stop_recording does not free rec_mem under one */
	pthread_mutex_t rlock = PTHREAD_MUTEX_INITIALIZER;
	int rec_cb = 0;
};

static HeroCamera *gCam;	/* the blob's callbacks carry no user pointer; one camera, opened once at a time */

static double now_s(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static int ctrl(HeroCamera *c, int type, void *val, int len, int timeout_ms)
{
	struct msm_ctrl_cmd cmd;

	memset(&cmd, 0, sizeof(cmd));
	cmd.timeout_ms = timeout_ms;
	cmd.type = type;
	cmd.length = len;
	cmd.value = val;
	cmd.resp_fd = c->camfd;
	if (ioctl(c->camfd, MSM_CAM_IOCTL_CTRL_COMMAND, &cmd) < 0) {
		ALOGE("ctrl %d: %s", type, strerror(errno));
		return -errno;
	}
	if (cmd.status != CAM_CTRL_SUCCESS) {
		ALOGW("ctrl %d: status %u", type, cmd.status);
		return -EIO;
	}
	return 0;
}

static int reg_buf(HeroCamera *c, int pfd, uint32_t off, uint32_t len, void *va, uint32_t cbcr, int type,
		   bool active, bool reg)
{
	struct msm_pmem_info i;

	memset(&i, 0, sizeof(i));
	i.type = type;
	i.fd = pfd;
	i.offset = off;
	i.len = len;
	i.vaddr = va;
	i.y_off = 0;
	i.cbcr_off = cbcr;
	i.vfe_can_write = active;
	if (ioctl(c->camfd, reg ? MSM_CAM_IOCTL_REGISTER_PMEM : MSM_CAM_IOCTL_UNREGISTER_PMEM, &i) < 0) {
		ALOGE("%sregister pmem type %d off %u: %s", reg ? "" : "un", type, off, strerror(errno));
		return -errno;
	}
	return 0;
}

static int pool_open(PmemPool *p, const char *dev, size_t len)
{
	p->fd = open(dev, O_RDWR);
	if (p->fd < 0) {
		ALOGE("open %s: %s", dev, strerror(errno));
		return -errno;
	}
	p->base = (uint8_t *)mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, p->fd, 0);
	if (p->base == MAP_FAILED) {
		ALOGE("mmap %s %zu: %s", dev, len, strerror(errno));
		close(p->fd);
		p->fd = -1;
		p->base = nullptr;
		return -ENOMEM;
	}
	p->len = len;
	return 0;
}

static void pool_close(PmemPool *p)
{
	if (p->base)
		munmap(p->base, p->len);
	if (p->fd >= 0)
		close(p->fd);
	p->base = nullptr;
	p->fd = -1;
	p->len = 0;
}

/* ---------------- NV21 -> RGB565 (BT.601, integer) ---------------- */
static inline uint16_t rgb565(int y, int u, int v)
{
	int c = (y - 16) * 298, r, g, b;

	if (c < 0)
		c = 0;
	r = (c + 409 * v + 128) >> 8;
	g = (c - 100 * u - 208 * v + 128) >> 8;
	b = (c + 516 * u + 128) >> 8;
	r = r < 0 ? 0 : (r > 255 ? 255 : r);
	g = g < 0 ? 0 : (g > 255 ? 255 : g);
	b = b < 0 ? 0 : (b > 255 ? 255 : b);
	return (uint16_t)(((r & 0xf8) << 8) | ((g & 0xfc) << 3) | (b >> 3));
}

/* The frames are in write-combined (uncached) pmem: byte reads there cost a bus transaction each (s15-c7a:
 * 250-410 ms per 640x480 frame). Each row is first copied with memcpy (burst loads) into a cached line buffer. */
static void nv21_to_rgb565(const uint8_t *src, int w, int h, uint16_t *dst, int stride);
enum { CVT_CPU, CVT_PPP, CVT_PPP_COPY };
enum { SCREEN_W = 480, SCREEN_H = 320 };	/* the Hero's 320x480 panel, landscape (the sensor's orientation) */
static int window_geometry(HeroCamera *c);
static void stop_recording_locked(HeroCamera *c);
static const char *const cvt_name[] = { "NV21->RGB565", "PPP", "PPP+copy" };

static int ppp_blit(HeroCamera *c, const uint8_t *src, int dfd, int dpitch_px)
{
	struct hero_ppp_blit b;

	memset(&b, 0, sizeof(b));
	b.src.width = c->pw;
	b.src.height = c->ph;
	b.src.format = MDP_Y_CBCR_H2V2;	/* NV21 (V first) is the vendor's "CBCR" (Cb in the MSB): ppptest, s15-p1 */
	b.src.offset = src - c->ppool.base;
	b.src.fd = c->ppool.fd;
	b.dst.width = dpitch_px;
	b.dst.height = c->wh;
	b.dst.format = MDP_RGB_565;
	b.dst.stride = dpitch_px * 2;
	b.dst.fd = dfd;
	b.src_rect.w = c->pw;
	b.src_rect.h = c->ph;
	b.dst_rect.w = c->ww;
	b.dst_rect.h = c->wh;
	return ioctl(c->pppfd, HERO_PPP_IOCTL_BLIT, &b) ? -errno : 0;
}

static void ppp_close(HeroCamera *c)
{
	if (c->pppfd >= 0)
		close(c->pppfd);
	c->pppfd = -1;
	pool_close(&c->rgb);
}

/* the preview frame into window buffer h (stride in pixels); returns 0 when the buffer is to be queued */
static int convert_frame(HeroCamera *c, const uint8_t *src, buffer_handle_t h, int stride)
{
	void *vaddr = nullptr;
	int rc;

	if (c->pppfd >= 0 && !c->ppp_direct_failed && h->numFds > 0) {
		rc = ppp_blit(c, src, h->data[0], stride);
		if (!rc) {
			c->cvt_mode = CVT_PPP;
			return 0;
		}
		c->ppp_direct_failed = true;	/* an ashmem buffer (gralloc.herohw3d keeps large opaque windows there) */
		ALOGI("preview: PPP into the window buffer refused (%s): PPP into pmem + copy", strerror(-rc));
	}
	if (c->pppfd >= 0 && c->rgb.base) {
		rc = ppp_blit(c, src, c->rgb.fd, c->ww);
		if (rc) {
			ALOGW("preview: PPP blit failed (%s): CPU conversion from now on", strerror(-rc));
			ppp_close(c);
		}
	}
	if (c->pppfd < 0 && (c->ww != c->pw || c->wh != c->ph)) {
		/* the PPP went away with the window at the scaled size: back to the full size for the CPU path; this
		 * buffer is too small (dropped) */
		c->ww = c->pw;
		c->wh = c->ph;
		window_geometry(c);
		return -1;
	}
	if (c->gralloc->lock(c->gralloc, h, GRALLOC_USAGE_SW_WRITE_OFTEN, 0, 0, c->ww, c->wh, &vaddr) || !vaddr)
		return -1;
	if (c->pppfd >= 0) {
		for (int y = 0; y < c->wh; y++)
			memcpy((uint8_t *)vaddr + (size_t)y * stride * 2, c->rgb.base + (size_t)y * c->ww * 2, c->ww * 2);
		c->cvt_mode = CVT_PPP_COPY;
	} else {
		nv21_to_rgb565(src, c->pw, c->ph, (uint16_t *)vaddr, stride);
		c->cvt_mode = CVT_CPU;
	}
	c->gralloc->unlock(c->gralloc, h);
	return 0;
}

static void nv21_to_rgb565(const uint8_t *src, int w, int h, uint16_t *dst, int stride)
{
	const uint8_t *vu = src + w * h;
	std::vector<uint8_t> line((size_t)w * 2);
	uint8_t *yl = line.data(), *cl = line.data() + w;
	int x, y;

	for (y = 0; y < h; y++) {
		uint16_t *d = dst + y * stride;

		memcpy(yl, src + (size_t)y * w, w);
		if (!(y & 1))
			memcpy(cl, vu + (size_t)(y >> 1) * w, w);

		for (x = 0; x < w; x += 2) {
			int v = cl[x] - 128, u = cl[x + 1] - 128;

			d[x] = rgb565(yl[x], u, v);
			d[x + 1] = rgb565(yl[x + 1], u, v);
		}
	}
}

/* ---------------- blob callbacks ---------------- */
static void on_frame(struct msm_frame *f)
{
	HeroCamera *c = gCam;
	uint8_t *src;

	if (!c || !c->frames_on)
		return;
	src = (uint8_t *)f->buffer + f->y_off;
	pthread_mutex_lock(&c->plock);
	if (c->window && c->gralloc) {
		buffer_handle_t *h = nullptr;
		int stride = 0;

		if (!c->window->dequeue_buffer(c->window, &h, &stride) && h) {
			double t0 = now_s();

			c->window->lock_buffer(c->window, h);
			if (!convert_frame(c, src, *h, stride)) {
				c->cvt_s += now_s() - t0;
				if (++c->cvt_frames == 60) {
					ALOGI("preview %dx%d -> %dx%d: %s %.1f ms/frame (60 frames)", c->pw, c->ph,
					      c->ww, c->wh, cvt_name[c->cvt_mode], c->cvt_s * 1000 / 60);
					c->cvt_frames = 0;
					c->cvt_s = 0;
				}
				c->window->enqueue_buffer(c->window, h);
			} else {
				c->window->cancel_buffer(c->window, h);
			}
		}
	}
	if ((c->msgs & CAMERA_MSG_PREVIEW_FRAME) && c->data_cb && c->get_memory) {
		size_t sz = (size_t)c->pw * c->ph * 3 / 2;
		camera_memory_t *m = c->get_memory(-1, sz, 1, c->user);

		if (m && m->data) {
			memcpy(m->data, src, sz);
			c->data_cb(CAMERA_MSG_PREVIEW_FRAME, m, 0, nullptr, c->user);
		}
		if (m)
			m->release(m);
	}
	pthread_mutex_unlock(&c->plock);
	pthread_mutex_lock(&c->rlock);
	if (c->recording && c->rec_mem && c->data_ts_cb && (c->msgs & CAMERA_MSG_VIDEO_FRAME)) {
		int i;

		for (i = 0; i < NREC && c->rec_busy[i]; i++)
			;
		if (i < NREC) {
			struct timespec t;
			uint8_t *dst = (uint8_t *)c->rec_mem->data + c->rec_sz * i;
			camera_data_timestamp_callback cb = c->data_ts_cb;
			camera_memory_t *mem = c->rec_mem;

			clock_gettime(CLOCK_MONOTONIC, &t);
			memcpy(dst, src, (size_t)c->pw * c->ph * 3 / 2);
			c->rec_busy[i] = true;
			c->rec_frames++;
			c->rec_cb++;
			pthread_mutex_unlock(&c->rlock);
			cb((int64_t)t.tv_sec * 1000000000LL + t.tv_nsec, CAMERA_MSG_VIDEO_FRAME, mem, i, c->user);
			pthread_mutex_lock(&c->rlock);
			c->rec_cb--;
		} else {
			c->rec_dropped++;
		}
	}
	pthread_mutex_unlock(&c->rlock);
}

static void on_jpeg_fragment(uint8_t *p, uint32_t n)
{
	if (gCam)
		gCam->jpeg.insert(gCam->jpeg.end(), p, p + n);
}

static void on_jpeg(jpeg_event_t st)
{
	HeroCamera *c = gCam;

	if (!c)
		return;
	pthread_mutex_lock(&c->jlock);
	c->jpeg_done = true;
	pthread_cond_signal(&c->jcond);
	pthread_mutex_unlock(&c->jlock);
	ALOGI("jpeg event %u, %zu bytes", st, c->jpeg.size());
}

static void on_shutter(common_crop_t *)
{
	/* the snapshot thread sends CAMERA_MSG_SHUTTER itself, once */
}

static void *frame_thread(void *arg)
{
	HeroCamera *c = gCam;

	c->b.cam_frame(arg);
	c->frame_thread_running = 0;
	return nullptr;
}

/* ---------------- preview ---------------- */
static void fill_dimension(HeroCamera *c)
{
	int w = 2048, h = 1536;

	c->params.getPictureSize(&w, &h);
	memset(&c->dim, 0, sizeof(c->dim));
	c->dim.picture_width = w;
	c->dim.picture_height = h;
	c->dim.display_width = c->pw;
	c->dim.display_height = c->ph;
	c->dim.ui_thumbnail_width = THUMB_W;
	c->dim.ui_thumbnail_height = THUMB_H;
}

static int window_geometry(HeroCamera *c)
{
	if (!c->window)
		return 0;
	if (c->window->set_buffer_count(c->window, 4) ||
	    c->window->set_usage(c->window, GRALLOC_USAGE_SW_WRITE_OFTEN) ||
	    c->window->set_buffers_geometry(c->window, c->ww, c->wh, HAL_PIXEL_FORMAT_RGB_565)) {
		ALOGE("preview window geometry %dx%d failed", c->ww, c->wh);
		return -EINVAL;
	}
	return 0;
}

static int start_preview_locked(HeroCamera *c)
{
	int i, rc;
	pthread_t t;

	if (c->previewing)
		return 0;
	c->params.getPreviewSize(&c->pw, &c->ph);
	c->ww = c->pw;
	c->wh = c->ph;
	{
		char v[PROPERTY_VALUE_MAX];

		property_get("hero.camera.ppp", v, "1");
		c->ppp_direct_failed = !strcmp(v, "copy");
		if (strcmp(v, "0")) {
			c->pppfd = open("/dev/hero_ppp", O_RDWR | O_CLOEXEC);
			/* the window at the screen's size (480x320 landscape, aspect kept, even): SurfaceFlinger then
			 * composes fewer pixels and the copy is shorter; hero.camera.ppp_scale=0 keeps the preview size */
			property_get("hero.camera.ppp_scale", v, "1");
			if (c->pppfd >= 0 && strcmp(v, "0") && (c->pw > SCREEN_W || c->ph > SCREEN_H)) {
				c->ww = SCREEN_W;
				c->wh = (SCREEN_W * c->ph / c->pw) & ~1;
				if (c->wh > SCREEN_H) {
					c->wh = SCREEN_H;
					c->ww = (SCREEN_H * c->pw / c->ph) & ~1;
				}
			}
			if (c->pppfd >= 0 && pool_open(&c->rgb, "/dev/pmem_adsp", ((size_t)c->ww * c->wh * 2 + 4095) & ~4095UL)) {
				ppp_close(c);
				c->ww = c->pw;
				c->wh = c->ph;
			}
			ALOGI("preview: %s, window %dx%d", c->pppfd >= 0 ? "MDP PPP conversion" : "CPU conversion", c->ww,
			      c->wh);
		}
	}
	pthread_mutex_lock(&c->plock);
	rc = window_geometry(c);
	pthread_mutex_unlock(&c->plock);
	if (rc) {
		ppp_close(c);
		return rc;
	}
	c->pbufsz = ((size_t)c->pw * c->ph * 3 / 2 + 4095) & ~4095UL;
	rc = pool_open(&c->ppool, "/dev/pmem_adsp", c->pbufsz * NBUF);
	if (rc) {
		ppp_close(c);
		return rc;
	}
	for (i = 0; i < NBUF; i++)
		reg_buf(c, c->ppool.fd, c->pbufsz * i, c->pbufsz, c->ppool.base + c->pbufsz * i, c->pw * c->ph,
			MSM_PMEM_OUTPUT2, i != NBUF - 1, true);
	fill_dimension(c);
	if (ctrl(c, CAMERA_SET_PARM_DIMENSION, &c->dim, sizeof(c->dim), 5000))
		ALOGW("set dimension failed");
	for (i = 0; i < NBUF; i++) {
		c->frames[i].fd = c->ppool.fd;
		c->frames[i].buffer = (unsigned long)(c->ppool.base + c->pbufsz * i);
		c->frames[i].y_off = 0;
		c->frames[i].cbcr_off = c->pw * c->ph;
		c->frames[i].path = MSM_FRAME_ENC;
	}
	c->frames_on = true;
	c->frame_thread_running = 1;
	if (pthread_create(&t, nullptr, frame_thread, &c->frames[NBUF - 1])) {
		c->frame_thread_running = 0;
		c->frames_on = false;
		ppp_close(c);
		return -errno;
	}
	pthread_detach(t);
	rc = ctrl(c, CAMERA_START_PREVIEW, nullptr, 0, 5000);
	if (rc) {
		ALOGE("start preview failed");
		c->frames_on = false;
		c->b.camframe_terminate();
		pthread_mutex_lock(&c->plock);
		ppp_close(c);
		pthread_mutex_unlock(&c->plock);
		return rc;
	}
	c->previewing = true;
	ALOGI("preview %dx%d started", c->pw, c->ph);
	return 0;
}

static void stop_preview_locked(HeroCamera *c, bool prepare_snapshot)
{
	double t0;
	int i;

	if (!c->previewing)
		return;
	stop_recording_locked(c);
	if (prepare_snapshot)
		ctrl(c, CAMERA_PREPARE_SNAPSHOT, nullptr, 0, 1000);
	c->frames_on = false;
	ctrl(c, CAMERA_STOP_PREVIEW, nullptr, 0, 5000);
	c->b.camframe_terminate();
	/* like the reference HAL: the camframe thread is detached; wait a little for it */
	t0 = now_s();
	while (c->frame_thread_running && now_s() - t0 < 3)
		usleep(20000);
	if (c->frame_thread_running)
		ALOGW("camframe thread still running after 3 s");
	for (i = 0; i < NBUF; i++)
		reg_buf(c, c->ppool.fd, c->pbufsz * i, c->pbufsz, c->ppool.base + c->pbufsz * i, c->pw * c->ph,
			MSM_PMEM_OUTPUT2, false, false);
	pthread_mutex_lock(&c->plock);
	ppp_close(c);
	pthread_mutex_unlock(&c->plock);
	pool_close(&c->ppool);
	c->previewing = false;
	ALOGI("preview stopped");
}

/* ---------------- JPEG (libjpeg-turbo) ----------------
 * The blob's own encoder has two engines: "q5" on the ADSP's JPEGTASK (/dev/adsp/JPEGTASK, not provided by this
 * kernel) and a software one written in ARMv7 NEON (SIGILL on the ARM1136, s15-c3g/c3h). So the HAL encodes the
 * NV21 main image itself; the rotation goes into an EXIF Orientation tag (no pixel rotation). */
static void exif_orientation(j_compress_ptr ci, int rotation)
{
	static const uint8_t hdr[] = {
		'E', 'x', 'i', 'f', 0, 0,
		'I', 'I', 0x2a, 0, 8, 0, 0, 0,		/* TIFF, little endian, IFD0 at 8 */
		1, 0,					/* 1 entry */
		0x12, 0x01, 3, 0, 1, 0, 0, 0,		/* Orientation, SHORT, count 1 */
		0, 0, 0, 0,				/* value (patched) */
		0, 0, 0, 0,				/* next IFD: none */
	};
	uint8_t b[sizeof(hdr)];
	int o = rotation == 90 ? 6 : rotation == 180 ? 3 : rotation == 270 ? 8 : 1;

	memcpy(b, hdr, sizeof(b));
	b[22] = (uint8_t)o;
	jpeg_write_marker(ci, JPEG_APP0 + 1, b, sizeof(b));
}

static int encode_jpeg(const uint8_t *nv21, int w, int h, int quality, int rotation, std::vector<uint8_t> &out)
{
	struct jpeg_compress_struct ci;
	struct jpeg_error_mgr err;
	unsigned char *mem = nullptr;
	unsigned long memsz = 0;
	std::vector<uint8_t> row((size_t)w * 3);
	const uint8_t *vu = nv21 + (size_t)w * h;

	ci.err = jpeg_std_error(&err);
	jpeg_create_compress(&ci);
	jpeg_mem_dest(&ci, &mem, &memsz);
	ci.image_width = w;
	ci.image_height = h;
	ci.input_components = 3;
	ci.in_color_space = JCS_YCbCr;
	jpeg_set_defaults(&ci);
	jpeg_set_quality(&ci, quality > 0 && quality <= 100 ? quality : 85, TRUE);
	ci.dct_method = JDCT_IFAST;
	jpeg_start_compress(&ci, TRUE);
	exif_orientation(&ci, rotation);
	std::vector<uint8_t> yrow(w), crow(w);	/* cached copies of the uncached pmem rows (see nv21_to_rgb565) */

	while (ci.next_scanline < ci.image_height) {
		const uint8_t *y = yrow.data(), *c = crow.data();
		uint8_t *d = row.data();

		memcpy(yrow.data(), nv21 + (size_t)ci.next_scanline * w, w);
		if (!(ci.next_scanline & 1))
			memcpy(crow.data(), vu + (size_t)(ci.next_scanline >> 1) * w, w);
		JSAMPROW rp = d;
		int x;

		for (x = 0; x < w; x++) {
			d[0] = y[x];
			d[1] = c[(x & ~1) + 1];	/* Cb (NV21: V first) */
			d[2] = c[x & ~1];	/* Cr */
			d += 3;
		}
		jpeg_write_scanlines(&ci, &rp, 1);
	}
	jpeg_finish_compress(&ci);
	jpeg_destroy_compress(&ci);
	out.assign(mem, mem + memsz);
	free(mem);
	return 0;
}

/* The blob's own encoder on the ADSP's JPEG task ("q5"; /dev/adsp/JPEGTASK, kernel hero_adspdev): fragments arrive
 * through mmcamera_jpegfragment_callback, the end through mmcamera_jpeg_callback. hero.camera.swjpeg=1 forces
 * libjpeg. */
static bool dsp_jpeg_usable(void)
{
	char v[PROPERTY_VALUE_MAX];

	property_get("hero.camera.swjpeg", v, "0");
	return strcmp(v, "1") && !access("/dev/adsp/JPEGTASK", R_OK | W_OK);
}

static bool blob_jpeg(HeroCamera *c, PmemPool *raw, PmemPool *th, common_crop_t *crop, std::vector<uint8_t> &out)
{
	struct timespec dl;
	int q;
	bool ok;

	c->jpeg.clear();
	c->jpeg_done = false;
	q = c->params.getInt(CameraParameters::KEY_JPEG_QUALITY);
	if (q > 0)
		c->b.jpeg_set_main_quality(q);
	q = c->params.getInt(CameraParameters::KEY_JPEG_THUMBNAIL_QUALITY);
	if (q > 0)
		c->b.jpeg_set_thumb_quality(q);
	q = c->params.getInt(CameraParameters::KEY_ROTATION);
	c->b.jpeg_set_rotation(q > 0 ? q : 0);
	if (!c->b.jpeg_encoder_init() || !c->b.jpeg_encoder_encode(&c->dim, th->base, th->fd, raw->base, raw->fd, crop)) {
		ALOGW("ADSP jpeg encoder refused; libjpeg instead");
		return false;
	}
	clock_gettime(CLOCK_REALTIME, &dl);
	dl.tv_sec += 20;
	pthread_mutex_lock(&c->jlock);
	while (!c->jpeg_done)
		if (pthread_cond_timedwait(&c->jcond, &c->jlock, &dl) == ETIMEDOUT)
			break;
	pthread_mutex_unlock(&c->jlock);
	c->b.jpeg_encoder_join();
	ok = c->jpeg_done && c->jpeg.size() > 2 && c->jpeg[0] == 0xff && c->jpeg[1] == 0xd8;
	if (ok)
		out.swap(c->jpeg);
	else
		ALOGW("ADSP jpeg: %s, %zu bytes; libjpeg instead", c->jpeg_done ? "bad output" : "timeout", c->jpeg.size());
	c->jpeg.clear();
	return ok;
}

/* ---------------- pictures ---------------- */
static void *snapshot_thread(void *arg)
{
	HeroCamera *c = (HeroCamera *)arg;
	PmemPool raw, th;
	common_crop_t crop;
	struct msm_ctrl_cmd cmd;
	int w, h;
	size_t rawsz, thsz;
	double t0 = now_s();

	pthread_mutex_lock(&c->lock);
	stop_preview_locked(c, true);
	fill_dimension(c);
	w = c->dim.picture_width;
	h = c->dim.picture_height;
	rawsz = ((size_t)w * h * 3 / 2 + 4095) & ~4095UL;
	thsz = ((size_t)THUMB_W * THUMB_H * 3 / 2 + 4095) & ~4095UL;
	if (pool_open(&raw, "/dev/pmem_camera", rawsz) || pool_open(&th, "/dev/pmem_adsp", thsz)) {
		ALOGE("picture buffers %dx%d: no memory", w, h);
		goto fail;
	}
	ctrl(c, CAMERA_SET_PARM_DIMENSION, &c->dim, sizeof(c->dim), 5000);
	reg_buf(c, raw.fd, 0, rawsz, raw.base, w * h, MSM_PMEM_MAINIMG, true, true);
	reg_buf(c, th.fd, 0, thsz, th.base, THUMB_W * THUMB_H, MSM_PMEM_THUMBNAIL, true, true);
	if (ctrl(c, CAMERA_START_SNAPSHOT, nullptr, 0, 5000)) {
		ALOGE("start snapshot failed");
		goto unreg;
	}
	if ((c->msgs & CAMERA_MSG_SHUTTER) && c->notify_cb)
		c->notify_cb(CAMERA_MSG_SHUTTER, 0, 0, c->user);
	memset(&cmd, 0, sizeof(cmd));
	memset(&crop, 0, sizeof(crop));
	cmd.timeout_ms = 10000;
	cmd.length = sizeof(crop);
	cmd.value = &crop;
	if (ioctl(c->camfd, MSM_CAM_IOCTL_GET_PICTURE, &cmd) < 0) {
		ALOGE("get picture: %s", strerror(errno));
		goto unreg;
	}
	ALOGI("picture %dx%d in %.0f ms", w, h, (now_s() - t0) * 1e3);
	if ((c->msgs & CAMERA_MSG_RAW_IMAGE_NOTIFY) && c->notify_cb)
		c->notify_cb(CAMERA_MSG_RAW_IMAGE_NOTIFY, 0, 0, c->user);
	if (c->msgs & CAMERA_MSG_COMPRESSED_IMAGE) {
		std::vector<uint8_t> jpg;
		const char *how = "libjpeg";

		t0 = now_s();
		if (dsp_jpeg_usable() && blob_jpeg(c, &raw, &th, &crop, jpg))
			how = "ADSP";
		else
			encode_jpeg(raw.base, w, h, c->params.getInt(CameraParameters::KEY_JPEG_QUALITY),
				    c->params.getInt(CameraParameters::KEY_ROTATION), jpg);
		ALOGI("jpeg (%s) %zu bytes in %.1f s", how, jpg.size(), now_s() - t0);
		if (!jpg.empty() && c->data_cb && c->get_memory) {
			camera_memory_t *m = c->get_memory(-1, jpg.size(), 1, c->user);

			if (m && m->data) {
				memcpy(m->data, jpg.data(), jpg.size());
				c->data_cb(CAMERA_MSG_COMPRESSED_IMAGE, m, 0, nullptr, c->user);
			}
			if (m)
				m->release(m);
		}
	}
unreg:
	reg_buf(c, raw.fd, 0, rawsz, raw.base, w * h, MSM_PMEM_MAINIMG, false, false);
	reg_buf(c, th.fd, 0, thsz, th.base, THUMB_W * THUMB_H, MSM_PMEM_THUMBNAIL, false, false);
	memset(&cmd, 0, sizeof(cmd));
	cmd.type = CAMERA_STOP_SNAPSHOT;
	cmd.resp_fd = -1;
	ioctl(c->camfd, MSM_CAM_IOCTL_CTRL_COMMAND_2, &cmd);
fail:
	pool_close(&raw);
	pool_close(&th);
	c->snapping = false;
	pthread_mutex_unlock(&c->lock);
	return nullptr;
}

/* ---------------- parameters ---------------- */
static void init_parameters(HeroCamera *c)
{
	CameraParameters &p = c->params;
	const struct camera_size_type *sz;
	int n = 0, i;

	/* 640x480 (s15-c6: 5.7 fps in a dim room, light-limited) and the screen's 480x320; no 320x240: LegacyCamera
	 * takes the 4:3 size nearest the screen height, which was 320x240, upscaled and soft on the 320x480 panel */
	p.setPreviewSize(640, 480);
	p.set(CameraParameters::KEY_SUPPORTED_PREVIEW_SIZES, "640x480,480x320,352x288,176x144");
	p.setPreviewFormat(CameraParameters::PIXEL_FORMAT_YUV420SP);
	p.set(CameraParameters::KEY_SUPPORTED_PREVIEW_FORMATS, CameraParameters::PIXEL_FORMAT_YUV420SP);
	p.setPreviewFrameRate(15);
	p.set(CameraParameters::KEY_SUPPORTED_PREVIEW_FRAME_RATES, "15");
	p.set(CameraParameters::KEY_PREVIEW_FPS_RANGE, "5000,15000");
	p.set(CameraParameters::KEY_SUPPORTED_PREVIEW_FPS_RANGE, "(5000,15000)");
	sz = c->b.snapshot_sizes(&n);
	c->picture_sizes = "";
	for (i = 0; sz && i < n; i++) {
		if (sz[i].width > 2592 || sz[i].height > 1952)
			continue;
		if (!c->picture_sizes.isEmpty())
			c->picture_sizes += ",";
		c->picture_sizes.appendFormat("%dx%d", sz[i].width, sz[i].height);
	}
	if (c->picture_sizes.isEmpty())
		c->picture_sizes = "2048x1536,1600x1200,1024x768,640x480";
	p.set(CameraParameters::KEY_SUPPORTED_PICTURE_SIZES, c->picture_sizes.string());
	p.setPictureSize(2048, 1536);
	p.setPictureFormat(CameraParameters::PIXEL_FORMAT_JPEG);
	p.set(CameraParameters::KEY_SUPPORTED_PICTURE_FORMATS, CameraParameters::PIXEL_FORMAT_JPEG);
	p.set(CameraParameters::KEY_JPEG_QUALITY, "85");
	p.set(CameraParameters::KEY_JPEG_THUMBNAIL_WIDTH, THUMB_W);
	p.set(CameraParameters::KEY_JPEG_THUMBNAIL_HEIGHT, THUMB_H);
	p.set(CameraParameters::KEY_JPEG_THUMBNAIL_QUALITY, "75");
	p.set(CameraParameters::KEY_SUPPORTED_JPEG_THUMBNAIL_SIZES, "512x384,0x0");
	p.set(CameraParameters::KEY_FOCUS_MODE, CameraParameters::FOCUS_MODE_FIXED);
	p.set(CameraParameters::KEY_SUPPORTED_FOCUS_MODES, CameraParameters::FOCUS_MODE_FIXED);
	p.set(CameraParameters::KEY_FOCUS_DISTANCES, "0.60,1.20,Infinity");
	p.set(CameraParameters::KEY_FOCAL_LENGTH, "3.53");
	p.set(CameraParameters::KEY_HORIZONTAL_VIEW_ANGLE, "51.2");
	p.set(CameraParameters::KEY_VERTICAL_VIEW_ANGLE, "39.4");
	p.set(CameraParameters::KEY_WHITE_BALANCE, CameraParameters::WHITE_BALANCE_AUTO);
	p.set(CameraParameters::KEY_SUPPORTED_WHITE_BALANCE, CameraParameters::WHITE_BALANCE_AUTO);
	p.set(CameraParameters::KEY_EXPOSURE_COMPENSATION, "0");
	p.set(CameraParameters::KEY_MAX_EXPOSURE_COMPENSATION, "0");
	p.set(CameraParameters::KEY_MIN_EXPOSURE_COMPENSATION, "0");
	p.set(CameraParameters::KEY_EXPOSURE_COMPENSATION_STEP, "0");
	p.set(CameraParameters::KEY_ZOOM_SUPPORTED, "false");	/* jpeglib.h defines FALSE */
	p.set(CameraParameters::KEY_VIDEO_SNAPSHOT_SUPPORTED, "false");
	/* Video frames are NV21 preview frames (no separate video size: the recorder sets the preview size). stagefright's
	 * CameraSource passes this key to strcmp unchecked (mediaserver crashed without it, s16-f1). */
	p.set(CameraParameters::KEY_VIDEO_FRAME_FORMAT, CameraParameters::PIXEL_FORMAT_YUV420SP);
	p.set(CameraParameters::KEY_ROTATION, "0");
}

static bool size_in_list(const char *list, int w, int h)
{
	char want[32];
	const char *p = list;
	size_t n;

	snprintf(want, sizeof(want), "%dx%d", w, h);
	n = strlen(want);
	while (p && *p) {
		if (!strncmp(p, want, n) && (p[n] == ',' || p[n] == 0))
			return true;
		p = strchr(p, ',');
		if (p)
			p++;
	}
	return false;
}

/* ---------------- camera_device_ops ---------------- */
#define CAM(d) ((HeroCamera *)(d)->priv)

static int set_preview_window(camera_device *d, preview_stream_ops *w)
{
	HeroCamera *c = CAM(d);
	int rc = 0;

	pthread_mutex_lock(&c->plock);
	c->window = w;
	if (w && c->previewing)
		rc = window_geometry(c);
	pthread_mutex_unlock(&c->plock);
	return rc;
}

static void set_callbacks(camera_device *d, camera_notify_callback n, camera_data_callback dc,
			  camera_data_timestamp_callback dt, camera_request_memory gm, void *user)
{
	HeroCamera *c = CAM(d);

	pthread_mutex_lock(&c->plock);
	c->notify_cb = n;
	c->data_cb = dc;
	c->data_ts_cb = dt;
	c->get_memory = gm;
	c->user = user;
	pthread_mutex_unlock(&c->plock);
}

static void enable_msg_type(camera_device *d, int32_t m) { CAM(d)->msgs |= m; }
static void disable_msg_type(camera_device *d, int32_t m) { CAM(d)->msgs &= ~m; }
static int msg_type_enabled(camera_device *d, int32_t m) { return (CAM(d)->msgs & m) == m; }

static int start_preview(camera_device *d)
{
	HeroCamera *c = CAM(d);
	int rc;

	pthread_mutex_lock(&c->lock);
	rc = c->snapping ? -EBUSY : start_preview_locked(c);
	pthread_mutex_unlock(&c->lock);
	return rc;
}

static void stop_preview(camera_device *d)
{
	HeroCamera *c = CAM(d);

	pthread_mutex_lock(&c->lock);
	stop_preview_locked(c, false);
	pthread_mutex_unlock(&c->lock);
}

static int preview_enabled(camera_device *d) { return CAM(d)->previewing; }
static int store_meta_data_in_buffers(camera_device *, int enable) { return enable ? -EINVAL : 0; }
static int start_recording(camera_device *d)
{
	HeroCamera *c = CAM(d);
	int rc = 0;

	pthread_mutex_lock(&c->lock);
	if (!c->previewing || !c->get_memory || !c->data_ts_cb) {
		rc = -EINVAL;
	} else if (!c->recording) {
		pthread_mutex_lock(&c->rlock);
		c->rec_sz = (size_t)c->pw * c->ph * 3 / 2;
		c->rec_mem = c->get_memory(-1, c->rec_sz, NREC, c->user);
		if (!c->rec_mem || !c->rec_mem->data) {
			if (c->rec_mem)
				c->rec_mem->release(c->rec_mem);
			c->rec_mem = nullptr;
			rc = -ENOMEM;
		} else {
			memset(c->rec_busy, 0, sizeof(c->rec_busy));
			c->rec_frames = c->rec_dropped = 0;
			c->recording = true;
			ALOGI("recording %dx%d started", c->pw, c->ph);
		}
		pthread_mutex_unlock(&c->rlock);
	}
	pthread_mutex_unlock(&c->lock);
	return rc;
}

static void stop_recording_locked(HeroCamera *c)
{
	if (!c->recording)
		return;
	pthread_mutex_lock(&c->rlock);
	c->recording = false;
	while (c->rec_cb) {	/* a video callback in flight still uses rec_mem */
		pthread_mutex_unlock(&c->rlock);
		usleep(2000);
		pthread_mutex_lock(&c->rlock);
	}
	if (c->rec_mem)
		c->rec_mem->release(c->rec_mem);	/* the recorder's references keep the memory until it lets go */
	c->rec_mem = nullptr;
	pthread_mutex_unlock(&c->rlock);
	ALOGI("recording stopped: %u frames, %u dropped (no free slot)", c->rec_frames, c->rec_dropped);
}

static void stop_recording(camera_device *d)
{
	HeroCamera *c = CAM(d);

	pthread_mutex_lock(&c->lock);
	stop_recording_locked(c);
	pthread_mutex_unlock(&c->lock);
}

static int recording_enabled(camera_device *d) { return CAM(d)->recording; }

static void release_recording_frame(camera_device *d, const void *opaque)
{
	HeroCamera *c = CAM(d);

	pthread_mutex_lock(&c->rlock);
	if (c->rec_mem && c->rec_sz) {
		uintptr_t off = (uintptr_t)opaque - (uintptr_t)c->rec_mem->data;
		size_t i = off / c->rec_sz;

		if ((uintptr_t)opaque >= (uintptr_t)c->rec_mem->data && i < NREC)
			c->rec_busy[i] = false;
	}
	pthread_mutex_unlock(&c->rlock);
}

static int auto_focus(camera_device *d)
{
	HeroCamera *c = CAM(d);

	/* fixed focus: report success at once, as fixed-focus HALs do */
	if ((c->msgs & CAMERA_MSG_FOCUS) && c->notify_cb)
		c->notify_cb(CAMERA_MSG_FOCUS, 1, 0, c->user);
	return 0;
}

static int cancel_auto_focus(camera_device *) { return 0; }

static int take_picture(camera_device *d)
{
	HeroCamera *c = CAM(d);
	pthread_attr_t a;

	pthread_mutex_lock(&c->lock);
	if (c->snapping) {
		pthread_mutex_unlock(&c->lock);
		return -EBUSY;
	}
	c->snapping = true;
	pthread_mutex_unlock(&c->lock);
	pthread_attr_init(&a);
	pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&c->snap_thread, &a, snapshot_thread, c)) {
		c->snapping = false;
		return -errno;
	}
	return 0;
}

static int cancel_picture(camera_device *) { return 0; }

static int set_parameters(camera_device *d, const char *s)
{
	HeroCamera *c = CAM(d);
	CameraParameters p;
	int pw, ph, w, h;

	p.unflatten(String8(s));
	p.getPreviewSize(&pw, &ph);
	p.getPictureSize(&w, &h);
	/* An unsupported size keeps the current one instead of failing the whole call: LegacyCamera's video mode asks for
	 * a 352x288 preview and a 2592x1952 snapshot and does not handle a setParameters error (the app crashed,
	 * s16-f1). A new preview size while the preview runs (the recorder switching to the video size) restarts it. */
	pthread_mutex_lock(&c->lock);
	if (!size_in_list(c->params.get(CameraParameters::KEY_SUPPORTED_PREVIEW_SIZES), pw, ph)) {
		ALOGW("preview size %dx%d not supported: keeping the current one", pw, ph);
		c->params.getPreviewSize(&pw, &ph);
	}
	if (!size_in_list(c->params.get(CameraParameters::KEY_SUPPORTED_PICTURE_SIZES), w, h)) {
		ALOGW("picture size %dx%d not supported: keeping the current one", w, h);
		c->params.getPictureSize(&w, &h);
	}
	bool restart = c->previewing && !c->snapping && (pw != c->pw || ph != c->ph);

	if (restart)
		stop_preview_locked(c, false);
	c->params.setPreviewSize(pw, ph);
	c->params.setPictureSize(w, h);
	if (restart && start_preview_locked(c))
		ALOGE("preview restart at %dx%d failed", pw, ph);
	if (p.get(CameraParameters::KEY_JPEG_QUALITY))
		c->params.set(CameraParameters::KEY_JPEG_QUALITY, p.get(CameraParameters::KEY_JPEG_QUALITY));
	if (p.get(CameraParameters::KEY_JPEG_THUMBNAIL_QUALITY))
		c->params.set(CameraParameters::KEY_JPEG_THUMBNAIL_QUALITY,
			      p.get(CameraParameters::KEY_JPEG_THUMBNAIL_QUALITY));
	if (p.get(CameraParameters::KEY_ROTATION))
		c->params.set(CameraParameters::KEY_ROTATION, p.get(CameraParameters::KEY_ROTATION));
	pthread_mutex_unlock(&c->lock);
	return 0;
}

static char *get_parameters(camera_device *d)
{
	HeroCamera *c = CAM(d);
	char *s;

	pthread_mutex_lock(&c->lock);
	s = strdup(c->params.flatten().string());
	pthread_mutex_unlock(&c->lock);
	return s;
}

static void put_parameters(camera_device *, char *s) { free(s); }
static int send_command(camera_device *, int32_t, int32_t, int32_t) { return 0; }

static void release(camera_device *d)
{
	HeroCamera *c = CAM(d);
	double t0 = now_s();

	while (c->snapping && now_s() - t0 < 30)
		usleep(50000);
	pthread_mutex_lock(&c->lock);
	stop_preview_locked(c, false);
	if (c->camfd >= 0) {
		ctrl(c, CAMERA_EXIT, nullptr, 0, 5000);
		c->b.release_cam_conf_thread();
		close(c->camfd);
		c->camfd = -1;
	}
	pthread_mutex_unlock(&c->lock);
}

static int dump(camera_device *, int) { return 0; }

static int close_device(hw_device_t *hw)
{
	HeroCamera *c = (HeroCamera *)((camera_device_t *)hw)->priv;

	release(&c->dev);
	gCam = nullptr;
	/* the blob stays loaded: its frame thread may still be unwinding (reference HAL comment) */
	delete c;
	return 0;
}

static camera_device_ops_t ops = {
	.set_preview_window = set_preview_window,
	.set_callbacks = set_callbacks,
	.enable_msg_type = enable_msg_type,
	.disable_msg_type = disable_msg_type,
	.msg_type_enabled = msg_type_enabled,
	.start_preview = start_preview,
	.stop_preview = stop_preview,
	.preview_enabled = preview_enabled,
	.store_meta_data_in_buffers = store_meta_data_in_buffers,
	.start_recording = start_recording,
	.stop_recording = stop_recording,
	.recording_enabled = recording_enabled,
	.release_recording_frame = release_recording_frame,
	.auto_focus = auto_focus,
	.cancel_auto_focus = cancel_auto_focus,
	.take_picture = take_picture,
	.cancel_picture = cancel_picture,
	.set_parameters = set_parameters,
	.get_parameters = get_parameters,
	.put_parameters = put_parameters,
	.send_command = send_command,
	.release = release,
	.dump = dump,
};

/* ---------------- module ---------------- */
static void *blob_lib;
static Blob blob;

#define SYM(field, name) do { *(void **)&blob.field = dlsym(blob_lib, name); \
	if (!blob.field) { ALOGE("dlsym %s: %s", name, dlerror()); return -ENOENT; } } while (0)

static int load_blob(void)
{
	char path[PROPERTY_VALUE_MAX];

	if (blob_lib)
		return 0;
	property_get("hero.camera.lib", path, "/system/lib/liboemcamera.so");
	blob_lib = dlopen(path, RTLD_NOW);
	if (!blob_lib) {
		ALOGE("dlopen %s: %s", path, dlerror());
		return -ENOENT;
	}
	blob.lib = blob_lib;
	SYM(launch_cam_conf_thread, "launch_cam_conf_thread");
	SYM(release_cam_conf_thread, "release_cam_conf_thread");
	SYM(cam_frame, "cam_frame");
	SYM(camframe_terminate, "camframe_terminate");
	SYM(snapshot_sizes, "default_sensor_get_snapshot_sizes");
	SYM(jpeg_encoder_init, "jpeg_encoder_init");
	SYM(jpeg_encoder_join, "jpeg_encoder_join");
	SYM(jpeg_encoder_encode, "jpeg_encoder_encode");
	SYM(jpeg_set_main_quality, "jpeg_encoder_setMainImageQuality");
	SYM(jpeg_set_thumb_quality, "jpeg_encoder_setThumbnailQuality");
	SYM(jpeg_set_rotation, "jpeg_encoder_setRotation");
	SYM(camframe_cb, "mmcamera_camframe_callback");
	SYM(jpegfrag_cb, "mmcamera_jpegfragment_callback");
	SYM(jpeg_cb, "mmcamera_jpeg_callback");
	SYM(shutter_cb, "mmcamera_shutter_callback");
	*blob.camframe_cb = on_frame;
	*blob.jpegfrag_cb = on_jpeg_fragment;
	*blob.jpeg_cb = on_jpeg;
	*blob.shutter_cb = on_shutter;
	ALOGI("loaded %s", path);
	return 0;
}

static int open_device(const hw_module_t *module, const char *id, hw_device_t **out)
{
	HeroCamera *c;
	const hw_module_t *gm = nullptr;
	int rc;

	if (strcmp(id, "0"))
		return -EINVAL;
	if (gCam)
		return -EUSERS;
	rc = load_blob();
	if (rc)
		return rc;
	c = new HeroCamera();
	c->b = blob;
	c->camfd = open("/dev/msm_camera/control0", O_RDWR);
	if (c->camfd < 0) {
		rc = -errno;
		ALOGE("open control0: %s", strerror(errno));
		delete c;
		return rc;
	}
	gCam = c;
	if (c->b.launch_cam_conf_thread()) {
		ALOGE("launch_cam_conf_thread failed");
		close(c->camfd);
		gCam = nullptr;
		delete c;
		return -EIO;
	}
	if (!hw_get_module(GRALLOC_HARDWARE_MODULE_ID, &gm))
		c->gralloc = (const gralloc_module_t *)gm;
	init_parameters(c);
	c->dev.common.tag = HARDWARE_DEVICE_TAG;
	c->dev.common.version = CAMERA_DEVICE_API_VERSION_1_0;
	c->dev.common.module = const_cast<hw_module_t *>(module);
	c->dev.common.close = close_device;
	c->dev.ops = &ops;
	c->dev.priv = c;
	*out = &c->dev.common;
	ALOGI("camera 0 open");
	return 0;
}

static int get_number_of_cameras(void) { return 1; }

static int get_camera_info(int id, struct camera_info *info)
{
	if (id != 0)
		return -EINVAL;
	info->facing = CAMERA_FACING_BACK;
	info->orientation = 90;		/* the sensor is mounted along the long side of the phone */
	info->device_version = CAMERA_DEVICE_API_VERSION_1_0;
	info->static_camera_characteristics = nullptr;
	info->resource_cost = 100;
	info->conflicting_devices = nullptr;
	info->conflicting_devices_length = 0;
	return 0;
}

static hw_module_methods_t methods = { .open = open_device };

extern "C" {
camera_module_t HAL_MODULE_INFO_SYM __attribute__((visibility("default"))) = {
	.common = {
		.tag = HARDWARE_MODULE_TAG,
		.module_api_version = CAMERA_MODULE_API_VERSION_1_0,
		.hal_api_version = HARDWARE_HAL_API_VERSION,
		.id = CAMERA_HARDWARE_MODULE_ID,
		.name = "HTC Hero camera (MT9P012, liboemcamera)",
		.author = "hero-art",
		.methods = &methods,
		.dso = nullptr,
		.reserved = { 0 },
	},
	.get_number_of_cameras = get_number_of_cameras,
	.get_camera_info = get_camera_info,
	.set_callbacks = nullptr,
	.get_vendor_tag_ops = nullptr,
	.open_legacy = nullptr,
	.set_torch_mode = nullptr,
	.init = nullptr,
	.reserved = { 0 },
};
}
