/*
 * herocam.c - hero-art stage 15 Cam3: a minimal native client of HTC's liboemcamera.so (Android 2.1 blob) on
 * Android 7.1, following the call sequence of the Eclair "libcamera2" QualcommCameraHardware (CyanogenMod
 * android_vendor_qcom_android-open, eclair; BSD) that was written for this blob generation:
 *
 *   dlopen; install mmcamera_camframe_callback / jpeg / shutter callbacks; open /dev/msm_camera/control0;
 *   launch_cam_conf_thread(); GET_SENSOR_INFO; default_sensor_get_snapshot_sizes();
 *   preview: pmem_adsp pool (4 NV21 buffers, all but the last writable by the VFE), REGISTER_PMEM (OUTPUT2),
 *            CAMERA_SET_PARM_DIMENSION, thread cam_frame(&frames[last]), CAMERA_START_PREVIEW; frames arrive in
 *            the callback; CAMERA_STOP_PREVIEW, camframe_terminate()
 *   snapshot (optional): CAMERA_PREPARE_SNAPSHOT, dimension, pmem_camera main image (MAINIMG) + pmem_adsp
 *            thumbnail (THUMBNAIL), CAMERA_START_SNAPSHOT, MSM_CAM_IOCTL_GET_PICTURE, then (optional) the
 *            blob's JPEG encoder (fragments through mmcamera_jpegfragment_callback)
 *   CAMERA_EXIT, release_cam_conf_thread()
 *
 * Usage: herocam LIB OUTDIR [preview WxH] [seconds] [snap WxH|-] [jpeg]
 * Writes OUTDIR/preview-N.nv21 (a few frames), OUTDIR/snap.nv21, OUTDIR/thumb.nv21, OUTDIR/snap.jpg; prints
 * a frame count, the frame rate and the mean luma of each saved frame (dark/bright sanity). Runs as root;
 * creates /dev/msm_camera/{control0,config0,frame0} from sysfs if ueventd has not.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dlfcn.h>
#include <android/dlext.h>
#include <pthread.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/sysmacros.h>
#include "msm_camera_uapi.h"

/* Command numbers of THIS blob, decoded from config_proc_ctrl_command's jump table (CAMERA.md; s15-c3a: the
 * reference HAL's numbers are for another blob build: its 37 "START_PREVIEW" is SET_PARM_ROLLOFF here, its 52
 * "EXIT" is GET_PARM_FOCUS_STEP, so the config thread never exited). Structures as in the reference. */
#define CAM_CTRL_SUCCESS		1
#define CAMERA_SET_PARM_DIMENSION	1
#define CAMERA_STOP_PREVIEW		38
#define CAMERA_START_PREVIEW		39
#define CAMERA_START_SNAPSHOT		40
#define CAMERA_START_RAW_SNAPSHOT	41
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

#define THUMB_W 512
#define THUMB_H 384
#define NBUF 4
#define PRELINK_BASE 0xa9400000UL	/* liboemcamera.so "PRE " tag */
#define PRELINK_SIZE 0x00140000UL	/* LOAD segments end at 0x12b82c */

struct pmem_region { unsigned long offset; unsigned long len; };
#define PMEM_GET_PHYS _IOW('p', 1, unsigned int)

static int (*L_launch_cam_conf_thread)(void);
static int (*L_release_cam_conf_thread)(void);
static void *(*L_cam_frame)(void *);
static int (*L_camframe_terminate)(void);
static const struct camera_size_type *(*L_snapshot_sizes)(int *len);
static bool (*L_jpeg_encoder_init)(void);
static void (*L_jpeg_encoder_join)(void);
static bool (*L_jpeg_encoder_encode)(const cam_ctrl_dimension_t *, const uint8_t *, int, const uint8_t *, int,
				     common_crop_t *);
static void (**L_camframe_cb)(struct msm_frame *);
static void (**L_jpegfrag_cb)(uint8_t *, uint32_t);
static void (**L_jpeg_cb)(jpeg_event_t);
static void (**L_shutter_cb)(common_crop_t *);

static const char *outdir;
static int pw = 480, ph = 320;
static volatile int nframes, saved;
static double t_first, t_last;
static uint8_t *pbase;
static size_t pbufsz;
static FILE *jpegf;
static volatile int jpeg_done;
static volatile int frame_thread_done;
static size_t jpeg_bytes;

static void *frame_thread(void *arg)
{
	L_cam_frame(arg);
	frame_thread_done = 1;
	return NULL;
}

static void dsp_stats(const char *when)
{
	char line[256];
	FILE *f = fopen("/proc/asound/MSM7K/msm7k", "r");
	int n = 0;

	if (!f)
		return;
	printf("-- dsp stats %s\n", when);
	while (fgets(line, sizeof(line), f) && n++ < 12)
		if (strstr(line, "irqs") || strstr(line, "VFETASK") || strstr(line, "QCAMTASK"))
			printf("   %s", line);
	fclose(f);
}

/* Android 2.x apriori trailer: "<base> PRE " in the last 8 bytes */
static int prelinked(const char *path)
{
	char t[4] = { 0 };
	int fd = open(path, O_RDONLY), ok = 0;

	if (fd >= 0) {
		ok = lseek(fd, -4, SEEK_END) >= 0 && read(fd, t, 4) == 4 && !memcmp(t, "PRE ", 4);
		close(fd);
	}
	return ok;
}

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static double mean_luma(const uint8_t *y, int w, int h)
{
	unsigned long long s = 0;
	int i;

	for (i = 0; i < w * h; i += 7)
		s += y[i];
	return (double)s / ((w * h + 6) / 7);
}

static void save(const char *name, const void *p, size_t len)
{
	char path[256];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", outdir, name);
	f = fopen(path, "wb");
	if (!f) {
		printf("save %s: %s\n", path, strerror(errno));
		return;
	}
	fwrite(p, 1, len, f);
	fclose(f);
}

static void on_frame(struct msm_frame *f)
{
	double t = now();
	int idx = (int)(((uint8_t *)f->buffer - pbase) / pbufsz);

	if (!nframes)
		t_first = t;
	t_last = t;
	nframes++;
	if (nframes == 1 || nframes == 2 || nframes == 5 || nframes == 30 || nframes == 60) {
		char name[64];

		snprintf(name, sizeof(name), "preview-%d.nv21", nframes);
		save(name, (void *)f->buffer, (size_t)pw * ph * 3 / 2);
		printf("frame %d (buffer %d): mean luma %.1f\n", nframes, idx,
		       mean_luma((uint8_t *)f->buffer + f->y_off, pw, ph));
		saved++;
	}
}

static void on_jpeg_fragment(uint8_t *p, uint32_t n)
{
	if (jpegf)
		fwrite(p, 1, n, jpegf);
	jpeg_bytes += n;
}

static void on_jpeg(jpeg_event_t st)
{
	printf("jpeg event %u, %zu bytes\n", st, jpeg_bytes);
	jpeg_done = 1;
}

static void on_shutter(common_crop_t *c)
{
	printf("shutter\n");
}

static int ctrl(int fd, int type, void *val, int len, int timeout)
{
	struct msm_ctrl_cmd c;
	double t0 = now();

	memset(&c, 0, sizeof(c));
	c.timeout_ms = timeout;
	c.type = type;
	c.length = len;
	c.value = val;
	c.resp_fd = fd;
	if (ioctl(fd, MSM_CAM_IOCTL_CTRL_COMMAND, &c) < 0) {
		printf("ctrl %d: ioctl %s (%.0f ms)\n", type, strerror(errno), (now() - t0) * 1e3);
		return -1;
	}
	printf("ctrl %d: status %u (%.0f ms)\n", type, c.status, (now() - t0) * 1e3);
	return c.status == CAM_CTRL_SUCCESS ? 0 : -1;
}

static int reg_buf(int camfd, int pfd, uint32_t off, uint32_t len, void *va, uint32_t cbcr, int type, int active,
		   bool reg)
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
	if (ioctl(camfd, reg ? MSM_CAM_IOCTL_REGISTER_PMEM : MSM_CAM_IOCTL_UNREGISTER_PMEM, &i) < 0) {
		printf("%sREGISTER_PMEM type %d off %u: %s\n", reg ? "" : "UN", type, off, strerror(errno));
		return -1;
	}
	return 0;
}

static void *pmem_pool(const char *dev, size_t len, int *fd)
{
	struct pmem_region r = { 0, 0 };
	void *p;

	*fd = open(dev, O_RDWR);
	if (*fd < 0) {
		printf("open %s: %s\n", dev, strerror(errno));
		return NULL;
	}
	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, *fd, 0);
	if (p == MAP_FAILED) {
		printf("mmap %s %zu: %s\n", dev, len, strerror(errno));
		close(*fd);
		return NULL;
	}
	ioctl(*fd, PMEM_GET_PHYS, &r);
	printf("%s: %zu KiB at phys 0x%08lx\n", dev, len >> 10, r.offset);
	return p;
}

static void make_nodes(void)
{
	static const char *const n[] = { "control0", "config0", "frame0" };
	int i;

	if (!access("/dev/msm_camera/control0", F_OK))
		return;
	mkdir("/dev/msm_camera", 0755);
	for (i = 0; i < 3; i++) {
		char sys[128], path[64], buf[32];
		unsigned maj, min;
		FILE *f;

		snprintf(sys, sizeof(sys), "/sys/class/msm_camera/%s/dev", n[i]);
		f = fopen(sys, "r");
		if (!f || !fgets(buf, sizeof(buf), f) || sscanf(buf, "%u:%u", &maj, &min) != 2) {
			printf("no %s\n", sys);
			continue;
		}
		fclose(f);
		snprintf(path, sizeof(path), "/dev/msm_camera/%s", n[i]);
		if (mknod(path, S_IFCHR | 0660, makedev(maj, min)))
			printf("mknod %s: %s\n", path, strerror(errno));
	}
	printf("created /dev/msm_camera nodes\n");
}

#define SYM(var, name) do { *(void **)&(var) = dlsym(lib, name); if (!(var)) { \
	printf("dlsym %s: %s\n", name, dlerror()); return 1; } } while (0)

int main(int argc, char **argv)
{
	int secs = 10, sw = 0, shh = 0, want_jpeg = 0, camfd, pfd, i, n = 0;
	struct msm_frame frames[NBUF];
	cam_ctrl_dimension_t dim;
	struct msm_camsensor_info si;
	const struct camera_size_type *sz;
	pthread_t ft;
	void *lib;
	double t0;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc < 3) {
		fprintf(stderr, "usage: herocam LIB OUTDIR [WxH] [seconds] [snapWxH|-] [jpeg]\n");
		return 2;
	}
	outdir = argv[2];
	if (argc > 3)
		sscanf(argv[3], "%dx%d", &pw, &ph);
	if (argc > 4)
		secs = atoi(argv[4]);
	if (argc > 5 && strcmp(argv[5], "-"))
		sscanf(argv[5], "%dx%d", &sw, &shh);
	want_jpeg = argc > 6 && !strcmp(argv[6], "jpeg");
	mkdir(outdir, 0700);
	make_nodes();

	/* The blob is prelinked at 0xa9400000 (Android 2.x apriori: "PRE " tag, the R_ARM_RELATIVE relocations
	 * applied and removed), so it only works at that base: reserve it and let the 7.1 linker load it there
	 * (s15-k2c: loaded elsewhere, it crashed on a mutex at its own prelinked .bss address). */
	t0 = now();
	if (!prelinked(argv[1])) {
		lib = dlopen(argv[1], RTLD_NOW);	/* stage6/tools/unprelink.py output: loads anywhere */
	} else {
		void *want = (void *)PRELINK_BASE;
		void *res = mmap(want, PRELINK_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		android_dlextinfo ext;

		if (res != want) {
			printf("cannot reserve 0x%08lx (got %p): %s\n", PRELINK_BASE, res, strerror(errno));
			return 1;
		}
		memset(&ext, 0, sizeof(ext));
		ext.flags = ANDROID_DLEXT_RESERVED_ADDRESS;
		ext.reserved_addr = res;
		ext.reserved_size = PRELINK_SIZE;
		lib = android_dlopen_ext(argv[1], RTLD_NOW, &ext);
	}
	if (!lib) {
		printf("dlopen %s: %s\n", argv[1], dlerror());
		return 1;
	}
	{
		void *sym = dlsym(lib, "launch_cam_conf_thread");
		Dl_info di;

		if (sym && dladdr(sym, &di))
			printf("liboemcamera loaded at %p (%s)\n", di.dli_fbase,
			       prelinked(argv[1]) ? "prelinked, reserved 0xa9400000" : "relocatable");
	}
	printf("dlopen: %.0f ms\n", (now() - t0) * 1e3);
	SYM(L_launch_cam_conf_thread, "launch_cam_conf_thread");
	SYM(L_release_cam_conf_thread, "release_cam_conf_thread");
	SYM(L_cam_frame, "cam_frame");
	SYM(L_camframe_terminate, "camframe_terminate");
	SYM(L_snapshot_sizes, "default_sensor_get_snapshot_sizes");
	SYM(L_jpeg_encoder_init, "jpeg_encoder_init");
	SYM(L_jpeg_encoder_join, "jpeg_encoder_join");
	SYM(L_jpeg_encoder_encode, "jpeg_encoder_encode");
	SYM(L_camframe_cb, "mmcamera_camframe_callback");
	SYM(L_jpegfrag_cb, "mmcamera_jpegfragment_callback");
	SYM(L_jpeg_cb, "mmcamera_jpeg_callback");
	SYM(L_shutter_cb, "mmcamera_shutter_callback");
	*L_camframe_cb = on_frame;
	*L_jpegfrag_cb = on_jpeg_fragment;
	*L_jpeg_cb = on_jpeg;
	*L_shutter_cb = on_shutter;

	camfd = open("/dev/msm_camera/control0", O_RDWR);
	if (camfd < 0) {
		printf("open control0: %s\n", strerror(errno));
		return 1;
	}
	t0 = now();
	if (L_launch_cam_conf_thread()) {
		printf("launch_cam_conf_thread failed\n");
		return 1;
	}
	printf("config thread up: %.0f ms\n", (now() - t0) * 1e3);
	memset(&si, 0, sizeof(si));
	if (!ioctl(camfd, MSM_CAM_IOCTL_GET_SENSOR_INFO, &si))
		printf("sensor '%.*s' flash %u\n", MAX_SENSOR_NAME, si.name, si.flash_enabled);
	sz = L_snapshot_sizes(&n);
	for (i = 0; sz && i < n; i++)
		printf("snapshot size %dx%d\n", sz[i].width, sz[i].height);

	/* preview */
	pbufsz = ((size_t)pw * ph * 3 / 2 + 4095) & ~4095UL;
	pbase = pmem_pool("/dev/pmem_adsp", pbufsz * NBUF, &pfd);
	if (!pbase)
		return 1;
	for (i = 0; i < NBUF; i++)
		reg_buf(camfd, pfd, pbufsz * i, pbufsz, pbase + pbufsz * i, pw * ph, MSM_PMEM_OUTPUT2, i != NBUF - 1,
			true);
	memset(&dim, 0, sizeof(dim));
	dim.picture_width = sw ? sw : 2048;
	dim.picture_height = shh ? shh : 1536;
	dim.display_width = pw;
	dim.display_height = ph;
	dim.ui_thumbnail_width = THUMB_W;
	dim.ui_thumbnail_height = THUMB_H;
	if (ctrl(camfd, CAMERA_SET_PARM_DIMENSION, &dim, sizeof(dim), 5000))
		printf("set dimension failed\n");
	for (i = 0; i < NBUF; i++) {
		frames[i].fd = pfd;
		frames[i].buffer = (unsigned long)(pbase + pbufsz * i);
		frames[i].y_off = 0;
		frames[i].cbcr_off = pw * ph;
		frames[i].path = MSM_FRAME_ENC;
	}
	dsp_stats("before preview");
	pthread_create(&ft, NULL, frame_thread, &frames[NBUF - 1]);
	pthread_detach(ft);
	t0 = now();
	if (ctrl(camfd, CAMERA_START_PREVIEW, NULL, 0, 5000))
		printf("start preview failed\n");
	while (now() - t0 < secs)
		usleep(200000);
	printf("preview %dx%d: %d frames in %.1f s (%.1f fps from the first)\n", pw, ph, nframes, now() - t0,
	       nframes > 1 ? (nframes - 1) / (t_last - t_first) : 0.0);
	if (sw)
		ctrl(camfd, CAMERA_PREPARE_SNAPSHOT, NULL, 0, 1000);
	dsp_stats("after preview");
	ctrl(camfd, CAMERA_STOP_PREVIEW, NULL, 0, 5000);
	L_camframe_terminate();
	/* the reference HAL never joins the camframe thread (it may not return); wait a little, then go on */
	t0 = now();
	while (!frame_thread_done && now() - t0 < 3)
		usleep(50000);
	printf("frame thread %s\n", frame_thread_done ? "ended" : "still running after 3 s");
	for (i = 0; i < NBUF; i++)
		reg_buf(camfd, pfd, pbufsz * i, pbufsz, pbase + pbufsz * i, pw * ph, MSM_PMEM_OUTPUT2, 0, false);

	/* snapshot */
	if (sw) {
		size_t rawsz = ((size_t)sw * shh * 3 / 2 + 4095) & ~4095UL, thsz = (THUMB_W * THUMB_H * 3 / 2 + 4095) & ~4095;
		int rfd, tfd;
		uint8_t *raw = pmem_pool("/dev/pmem_camera", rawsz, &rfd);
		uint8_t *th = pmem_pool("/dev/pmem_adsp", thsz, &tfd);
		common_crop_t crop;
		struct msm_ctrl_cmd c;

		if (!raw || !th)
			goto out;
		ctrl(camfd, CAMERA_SET_PARM_DIMENSION, &dim, sizeof(dim), 5000);
		reg_buf(camfd, rfd, 0, rawsz, raw, sw * shh, MSM_PMEM_MAINIMG, 1, true);
		reg_buf(camfd, tfd, 0, thsz, th, THUMB_W * THUMB_H, MSM_PMEM_THUMBNAIL, 1, true);
		t0 = now();
		ctrl(camfd, CAMERA_START_SNAPSHOT, NULL, 0, 5000);
		memset(&c, 0, sizeof(c));
		memset(&crop, 0, sizeof(crop));
		c.timeout_ms = 5000;
		c.length = sizeof(crop);
		c.value = &crop;
		if (ioctl(camfd, MSM_CAM_IOCTL_GET_PICTURE, &c) < 0)
			printf("GET_PICTURE: %s\n", strerror(errno));
		else
			printf("picture %dx%d in %.0f ms, mean luma %.1f; crop in2 %ux%u out2 %ux%u\n", sw, shh,
			       (now() - t0) * 1e3, mean_luma(raw, sw, shh), crop.in2_w, crop.in2_h, crop.out2_w,
			       crop.out2_h);
		save("snap.nv21", raw, (size_t)sw * shh * 3 / 2);
		save("thumb.nv21", th, THUMB_W * THUMB_H * 3 / 2);
		if (want_jpeg) {
			char path[256];

			snprintf(path, sizeof(path), "%s/snap.jpg", outdir);
			jpegf = fopen(path, "wb");
			t0 = now();
			if (L_jpeg_encoder_init() &&
			    L_jpeg_encoder_encode(&dim, th, tfd, raw, rfd, &crop)) {
				while (!jpeg_done && now() - t0 < 60)
					usleep(100000);
				L_jpeg_encoder_join();
				printf("jpeg: %zu bytes in %.1f s\n", jpeg_bytes, now() - t0);
			} else {
				printf("jpeg encoder failed\n");
			}
			if (jpegf)
				fclose(jpegf);
		}
		reg_buf(camfd, rfd, 0, rawsz, raw, sw * shh, MSM_PMEM_MAINIMG, 0, false);
		reg_buf(camfd, tfd, 0, thsz, th, THUMB_W * THUMB_H, MSM_PMEM_THUMBNAIL, 0, false);
		{
			struct msm_ctrl_cmd s;

			memset(&s, 0, sizeof(s));
			s.type = CAMERA_STOP_SNAPSHOT;
			s.resp_fd = -1;
			ioctl(camfd, MSM_CAM_IOCTL_CTRL_COMMAND_2, &s);
		}
	}
out:
	ctrl(camfd, CAMERA_EXIT, NULL, 0, 5000);
	L_release_cam_conf_thread();
	close(camfd);
	printf("done: %d frames, %d saved\n", nframes, saved);
	return 0;
}
