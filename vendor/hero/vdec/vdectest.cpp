/*
 * vdectest: drive the stock Qualcomm OMX video decoders of the HTC Hero (HTC 2.1 libOmxH264Dec.so /
 * libOmxMpeg4Dec.so, which decode on the ADSP's VIDEOTASK) directly, without the Android media framework
 * (hero-art VIDEO-DEC.md). It proves the hardware path and measures it: frames per second with the decoder
 * running flat out, CPU time used, and per-frame checksums / an optional raw dump to compare with a PC decode.
 *
 * usage: vdectest [-n frames] [-o out.yuv] [-w W -h H] avc|mpeg4|h263 FILE
 *   FILE: an elementary stream (H.264 Annex B with start codes, MPEG-4 Part 2 .m4v, H.263 .263),
 *         split into access units here by start codes.
 * The component is created the way libOmxCore's OMX_GetHandle does it (get_omx_component_factory_fn +
 * qc_omx_create_component_wrapper + qc_omx_component_init), so the mpeg4/h263 decoders, which libOmxCore's
 * table does not list, work too. Libraries come from VDEC_LIBDIR (default /system/lib).
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/times.h>
#include <time.h>
#include <unistd.h>
#include <vector>

#include <OMX_Component.h>
#include <OMX_Core.h>
#include <OMX_Video.h>
#include <OMX_IVCommon.h>

#define LOG(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#define DIE(...) do { LOG(__VA_ARGS__); exit(1); } while (0)

static double now() { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

template <class T> static void init_struct(T *p) {
	memset(p, 0, sizeof(*p));
	p->nSize = sizeof(*p);
	p->nVersion.s.nVersionMajor = 1;
	p->nVersion.s.nVersionMinor = 1;
}

/* ---- access units from an elementary stream ---- */
struct Unit { size_t off, len; bool config; };

static std::vector<Unit> split(const uint8_t *d, size_t n, const char *codec)
{
	std::vector<size_t> starts;      /* offsets of 00 00 01 (or 00 00 00 01) start codes */
	std::vector<Unit> u;
	bool avc = !strcmp(codec, "avc"), h263 = !strcmp(codec, "h263");
	for (size_t i = 0; i + 3 < n; i++) {
		if (d[i] || d[i + 1]) continue;
		if (h263) {            /* picture start code: 0000 0000 0000 0000 1000 00xx (byte aligned here) */
			if ((d[i + 2] & 0xfc) == 0x80) { starts.push_back(i); i += 2; }
			continue;
		}
		if (d[i + 2] == 1) { starts.push_back(i && !d[i - 1] ? i - 1 : i); i += 2; }
	}
	if (starts.empty()) return u;
	starts.push_back(n);
	if (h263) {
		for (size_t k = 0; k + 1 < starts.size(); k++) u.push_back({starts[k], starts[k + 1] - starts[k], false});
		return u;
	}
	/* group NAL units / MPEG-4 start codes into access units */
	size_t cur = starts[0]; bool have_pic = false, cfg = true;
	for (size_t k = 0; k + 1 < starts.size(); k++) {
		size_t s = starts[k], sc = d[s + 2] == 1 ? s + 3 : s + 4;
		bool pic;
		if (avc) { int t = d[sc] & 0x1f; pic = t == 1 || t == 5; }
		else pic = d[sc] == 0xb6;                       /* VOP */
		if (pic) {
			if (cfg && s > cur) { u.push_back({cur, s - cur, true}); cur = s; }   /* SPS/PPS or VOS/VO/VOL */
			cfg = false;
			if (have_pic) { u.push_back({cur, s - cur, false}); cur = s; }
			have_pic = true;
		} else if (have_pic) {
			/* a parameter set / header after a picture starts the next unit (AVC: also AUD/SEI) */
			u.push_back({cur, s - cur, false}); cur = s; have_pic = false;
		}
	}
	if (n > cur) u.push_back({cur, n - cur, cfg});
	return u;
}

/* ---- OMX plumbing ---- */
struct Ctx {
	pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
	pthread_cond_t c = PTHREAD_COND_INITIALIZER;
	OMX_STATETYPE state = OMX_StateLoaded;
	std::vector<OMX_BUFFERHEADERTYPE *> free_in, done_out;
	int port_settings = 0, eos = 0, errors = 0, flush_done = 0, port_cmd = 0;
} g;

static OMX_ERRORTYPE on_event(OMX_HANDLETYPE, OMX_PTR, OMX_EVENTTYPE e, OMX_U32 d1, OMX_U32 d2, OMX_PTR)
{
	pthread_mutex_lock(&g.m);
	switch (e) {
	case OMX_EventCmdComplete:
		if (d1 == OMX_CommandStateSet) { g.state = (OMX_STATETYPE)d2; LOG("event: state %u", (unsigned)d2); }
		else if (d1 == OMX_CommandFlush) { g.flush_done++; LOG("event: flush done port %u", (unsigned)d2); }
		else { g.port_cmd++; LOG("event: command %u done port %u", (unsigned)d1, (unsigned)d2); }
		break;
	case OMX_EventPortSettingsChanged:
		g.port_settings++; LOG("event: port settings changed port %u data2 0x%x", (unsigned)d1, (unsigned)d2);
		break;
	case OMX_EventBufferFlag:
		if (d2 & OMX_BUFFERFLAG_EOS) g.eos = 1;
		LOG("event: buffer flag port %u flags 0x%x", (unsigned)d1, (unsigned)d2);
		break;
	case OMX_EventError:
		g.errors++; LOG("event: ERROR 0x%x data2 0x%x", (unsigned)d1, (unsigned)d2);
		break;
	default:
		LOG("event: %d %u %u", e, (unsigned)d1, (unsigned)d2);
	}
	pthread_cond_broadcast(&g.c);
	pthread_mutex_unlock(&g.m);
	return OMX_ErrorNone;
}

static OMX_ERRORTYPE on_empty(OMX_HANDLETYPE, OMX_PTR, OMX_BUFFERHEADERTYPE *b)
{
	pthread_mutex_lock(&g.m); g.free_in.push_back(b); pthread_cond_broadcast(&g.c); pthread_mutex_unlock(&g.m);
	return OMX_ErrorNone;
}

static OMX_ERRORTYPE on_fill(OMX_HANDLETYPE, OMX_PTR, OMX_BUFFERHEADERTYPE *b)
{
	pthread_mutex_lock(&g.m); g.done_out.push_back(b); pthread_cond_broadcast(&g.c); pthread_mutex_unlock(&g.m);
	return OMX_ErrorNone;
}

static OMX_CALLBACKTYPE cbs = { on_event, on_empty, on_fill };

static bool wait_for(bool (*cond)(), double secs)
{
	double end = now() + secs;
	pthread_mutex_lock(&g.m);
	while (!cond()) {
		struct timespec ts; double t = end;
		if (now() >= end) { pthread_mutex_unlock(&g.m); return false; }
		ts.tv_sec = (time_t)t; ts.tv_nsec = (long)((t - ts.tv_sec) * 1e9);
		/* CLOCK_REALTIME based cond: use a short relative wait instead */
		struct timeval tv; gettimeofday(&tv, NULL);
		ts.tv_sec = tv.tv_sec; ts.tv_nsec = tv.tv_usec * 1000 + 50000000;
		if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
		pthread_cond_timedwait(&g.c, &g.m, &ts);
	}
	pthread_mutex_unlock(&g.m);
	return true;
}

static OMX_STATETYPE want;
static bool state_is() { return g.state == want || g.errors; }

static void set_state(OMX_HANDLETYPE h, OMX_STATETYPE s, void (*between)(void) = NULL)
{
	OMX_ERRORTYPE e = OMX_SendCommand(h, OMX_CommandStateSet, s, NULL);
	if (e) DIE("SendCommand state %d: 0x%x", s, e);
	if (between) between();
	want = s;
	if (!wait_for(state_is, 10) || g.errors) DIE("state %d not reached (now %d, errors %d)", s, g.state, g.errors);
}

static unsigned long cpu_ticks() { struct tms t; times(&t); return t.tms_utime + t.tms_stime; }
static unsigned long long sys_busy(unsigned long long *total)
{
	unsigned long long v[10] = {0}; FILE *f = fopen("/proc/stat", "r");
	if (!f) return 0;
	if (fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) < 4) v[0] = 0;
	fclose(f);
	*total = v[0] + v[1] + v[2] + v[3] + v[4] + v[5] + v[6] + v[7];
	return *total - v[3] - v[4];
}

static uint32_t adler(const uint8_t *p, size_t n) { uint32_t a = 1, b = 0; while (n--) { a = (a + *p++) % 65521; b = (b + a) % 65521; } return b << 16 | a; }

/* the Qualcomm platform private list (eclair OMX_QCOMExtns.h): where the output frame's pmem is, for the MDP */
struct qc_pmem_info { OMX_U32 pmem_fd, offset; };
struct qc_entry { OMX_U32 type; OMX_PTR entry; };
struct qc_list { OMX_U32 nEntries; qc_entry *entryList; };

static void dump_private(OMX_BUFFERHEADERTYPE *b)
{
	LOG("  header %p: pBuffer %p alloc %u offset %u, platform private %p, output port private %p, app %p",
	    b, b->pBuffer, (unsigned)b->nAllocLen, (unsigned)b->nOffset, b->pPlatformPrivate, b->pOutputPortPrivate,
	    b->pAppPrivate);
	qc_list *l = (qc_list *)b->pPlatformPrivate;
	if (!l || l->nEntries > 4 || !l->entryList) return;
	for (unsigned i = 0; i < l->nEntries; i++) {
		qc_entry *e = &l->entryList[i];
		qc_pmem_info *pi = (qc_pmem_info *)e->entry;
		LOG("  platform entry %u: type %u, pmem_fd 0x%x offset %u", i, (unsigned)e->type, pi ? (unsigned)pi->pmem_fd : 0,
		    pi ? (unsigned)pi->offset : 0);
		if (pi && pi->pmem_fd > 0x10000) {   /* a MemoryHeapBase pointer (the open omx_vdec's VideoHeap): mFD at +4 */
			int fd = ((int *)pi->pmem_fd)[1];
			char path[64], link[128] = "";
			snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
			ssize_t n = readlink(path, link, sizeof link - 1);
			if (n > 0) link[n] = 0;
			LOG("    heap object: fd %d -> %s, base %p size %u", fd, link, ((void **)pi->pmem_fd)[3],
			    ((unsigned *)pi->pmem_fd)[2]);
		}
	}
}

static OMX_HANDLETYPE H;
static std::vector<OMX_BUFFERHEADERTYPE *> inb, outb;
static OMX_PARAM_PORTDEFINITIONTYPE pin, pout;

static void alloc_buffers()
{
	for (unsigned i = 0; i < pin.nBufferCountActual; i++) {
		OMX_BUFFERHEADERTYPE *b = NULL;
		OMX_ERRORTYPE e = OMX_AllocateBuffer(H, &b, 0, NULL, pin.nBufferSize);
		if (e) DIE("AllocateBuffer in %u: 0x%x", i, e);
		inb.push_back(b);
	}
	for (unsigned i = 0; i < pout.nBufferCountActual; i++) {
		OMX_BUFFERHEADERTYPE *b = NULL;
		OMX_ERRORTYPE e = OMX_AllocateBuffer(H, &b, 1, NULL, pout.nBufferSize);
		if (e) DIE("AllocateBuffer out %u: 0x%x", i, e);
		outb.push_back(b);
	}
	LOG("allocated %zu input x %u B, %zu output x %u B", inb.size(), (unsigned)pin.nBufferSize, outb.size(),
	    (unsigned)pout.nBufferSize);
}

static void free_buffers()
{
	for (auto b : inb) OMX_FreeBuffer(H, 0, b);
	for (auto b : outb) OMX_FreeBuffer(H, 1, b);
}

int main(int argc, char **argv)
{
	int maxframes = 0, opt, W = 0, Hh = 0; const char *dump = NULL;
	while ((opt = getopt(argc, argv, "n:o:w:h:")) != -1)
		switch (opt) {
		case 'n': maxframes = atoi(optarg); break;
		case 'o': dump = optarg; break;
		case 'w': W = atoi(optarg); break;
		case 'h': Hh = atoi(optarg); break;
		default: DIE("usage: vdectest [-n frames] [-o out.yuv] [-w W -h H] avc|mpeg4|h263 FILE");
		}
	if (argc - optind != 2) DIE("usage: vdectest [-n frames] [-o out.yuv] [-w W -h H] avc|mpeg4|h263 FILE");
	const char *codec = argv[optind], *file = argv[optind + 1];
	const char *lib, *name, *role; OMX_VIDEO_CODINGTYPE coding;
	if (!strcmp(codec, "avc")) { lib = "libOmxH264Dec.so"; name = "OMX.qcom.video.decoder.avc"; role = "video_decoder.avc"; coding = OMX_VIDEO_CodingAVC; }
	else if (!strcmp(codec, "mpeg4")) { lib = "libOmxMpeg4Dec.so"; name = "OMX.qcom.video.decoder.mpeg4"; role = "video_decoder.mpeg4"; coding = OMX_VIDEO_CodingMPEG4; }
	else if (!strcmp(codec, "h263")) { lib = "libOmxMpeg4Dec.so"; name = "OMX.qcom.video.decoder.h263"; role = "video_decoder.h263"; coding = OMX_VIDEO_CodingH263; }
	else DIE("codec: avc, mpeg4 or h263");
	(void)role;

	/* the stream */
	int fd = open(file, O_RDONLY); struct stat st;
	if (fd < 0 || fstat(fd, &st)) DIE("%s: %s", file, strerror(errno));
	std::vector<uint8_t> data(st.st_size);
	if (read(fd, data.data(), st.st_size) != st.st_size) DIE("read %s", file);
	close(fd);
	std::vector<Unit> units = split(data.data(), data.size(), codec);
	unsigned ncfg = 0; for (auto &x : units) ncfg += x.config;
	LOG("%s: %zu bytes, %zu units (%u config)", file, data.size(), units.size(), ncfg);
	if (units.empty()) DIE("no start codes");

	/* the component */
	char path[256]; const char *dir = getenv("VDEC_LIBDIR"); if (!dir) dir = "/system/lib";
	snprintf(path, sizeof path, "%s/libOmxCore.so", dir);
	void *core = dlopen(path, RTLD_NOW); if (!core) DIE("dlopen %s: %s", path, dlerror());
	/* the component's NEEDED libmm-adspsvc.so is not on the linker's path here: load it by full path first */
	snprintf(path, sizeof path, "%s/libmm-adspsvc.so", dir);
	if (!dlopen(path, RTLD_NOW | RTLD_GLOBAL)) DIE("dlopen %s: %s", path, dlerror());
	snprintf(path, sizeof path, "%s/%s", dir, lib);
	void *comp = dlopen(path, RTLD_NOW); if (!comp) DIE("dlopen %s: %s", path, dlerror());
	typedef void *(*factory_fn)(void);
	typedef void *(*wrap_fn)(void *);
	typedef OMX_ERRORTYPE (*init_fn)(OMX_HANDLETYPE, OMX_STRING);
	typedef OMX_ERRORTYPE (*setcb_fn)(OMX_HANDLETYPE, OMX_CALLBACKTYPE *, OMX_PTR);
	typedef OMX_ERRORTYPE (*deinit_fn)(OMX_HANDLETYPE);
	factory_fn factory = (factory_fn)dlsym(comp, "get_omx_component_factory_fn");
	wrap_fn wrap = (wrap_fn)dlsym(core, "qc_omx_create_component_wrapper");
	init_fn cinit = (init_fn)dlsym(core, "qc_omx_component_init");
	setcb_fn setcb = (setcb_fn)dlsym(core, "qc_omx_component_set_callbacks");
	deinit_fn deinit = (deinit_fn)dlsym(core, "qc_omx_component_deinit");
	if (!factory || !wrap || !cinit || !setcb || !deinit) DIE("missing symbols");
	void *obj = factory(); if (!obj) DIE("factory returned NULL");
	H = (OMX_HANDLETYPE)wrap(obj); if (!H) DIE("wrapper returned NULL");
	OMX_ERRORTYPE e = cinit(H, (OMX_STRING)name); if (e) DIE("component init %s: 0x%x", name, e);
	setcb(H, &cbs, NULL);
	LOG("component %s from %s", name, lib);

	/* ports */
	init_struct(&pin); pin.nPortIndex = 0;
	init_struct(&pout); pout.nPortIndex = 1;
	if ((e = OMX_GetParameter(H, OMX_IndexParamPortDefinition, &pin))) DIE("get port 0: 0x%x", e);
	if (W && Hh) {
		pin.format.video.nFrameWidth = W; pin.format.video.nFrameHeight = Hh;
		pin.format.video.eCompressionFormat = coding;
		if ((e = OMX_SetParameter(H, OMX_IndexParamPortDefinition, &pin))) LOG("set port 0 size: 0x%x", e);
		OMX_GetParameter(H, OMX_IndexParamPortDefinition, &pin);
	}
	if ((e = OMX_GetParameter(H, OMX_IndexParamPortDefinition, &pout))) DIE("get port 1: 0x%x", e);
	LOG("in: %ux%u %u buffers (min %u) of %u B; out: %ux%u stride %d slice %u color 0x%x, %u buffers (min %u) of %u B",
	    (unsigned)pin.format.video.nFrameWidth, (unsigned)pin.format.video.nFrameHeight, (unsigned)pin.nBufferCountActual,
	    (unsigned)pin.nBufferCountMin, (unsigned)pin.nBufferSize, (unsigned)pout.format.video.nFrameWidth,
	    (unsigned)pout.format.video.nFrameHeight, (int)pout.format.video.nStride, (unsigned)pout.format.video.nSliceHeight,
	    (unsigned)pout.format.video.eColorFormat, (unsigned)pout.nBufferCountActual, (unsigned)pout.nBufferCountMin,
	    (unsigned)pout.nBufferSize);

	/* Loaded -> Idle (buffers allocated in between) -> Executing */
	set_state(H, OMX_StateIdle, alloc_buffers);
	set_state(H, OMX_StateExecuting);
	g.free_in = inb;
	for (auto b : outb) { b->nFilledLen = 0; if ((e = OMX_FillThisBuffer(H, b))) LOG("FTB: 0x%x", e); }

	FILE *out = dump ? fopen(dump, "wb") : NULL;
	size_t next = 0; unsigned frames = 0, fed = 0; double t0 = now(), tfirst = 0;
	unsigned long c0 = cpu_ticks(); unsigned long long tot0, busy0 = sys_busy(&tot0);
	bool sent_eos = false;
	int handled_settings = 0;
	while (!g.eos && !g.errors) {
		if (g.port_settings > handled_settings) {
			/* output reconfiguration: disable the port (the component returns its buffers), free them, read the new
			 * definition, enable with new buffers */
			handled_settings = g.port_settings;
			int done0 = g.port_cmd;
			LOG("reconfiguring the output port");
			if ((e = OMX_SendCommand(H, OMX_CommandPortDisable, 1, NULL))) DIE("PortDisable: 0x%x", e);
			double tend = now() + 10;
			for (;;) {
				pthread_mutex_lock(&g.m);
				std::vector<OMX_BUFFERHEADERTYPE *> back; back.swap(g.done_out);
				pthread_mutex_unlock(&g.m);
				for (auto b : back) {
					for (size_t k = 0; k < outb.size(); k++)
						if (outb[k] == b) { OMX_FreeBuffer(H, 1, b); outb.erase(outb.begin() + k); break; }
				}
				if (g.port_cmd > done0 && outb.empty()) break;
				if (now() > tend) DIE("port disable did not complete (%zu output buffers left)", outb.size());
				usleep(5000);
			}
			OMX_GetParameter(H, OMX_IndexParamPortDefinition, &pout);
			LOG("new output: %ux%u stride %d slice %u, %u buffers of %u B", (unsigned)pout.format.video.nFrameWidth,
			    (unsigned)pout.format.video.nFrameHeight, (int)pout.format.video.nStride,
			    (unsigned)pout.format.video.nSliceHeight, (unsigned)pout.nBufferCountActual, (unsigned)pout.nBufferSize);
			int done1 = g.port_cmd;
			if ((e = OMX_SendCommand(H, OMX_CommandPortEnable, 1, NULL))) DIE("PortEnable: 0x%x", e);
			for (unsigned i = 0; i < pout.nBufferCountActual; i++) {
				OMX_BUFFERHEADERTYPE *b = NULL;
				if ((e = OMX_AllocateBuffer(H, &b, 1, NULL, pout.nBufferSize))) DIE("AllocateBuffer out: 0x%x", e);
				outb.push_back(b);
			}
			tend = now() + 10;
			while (g.port_cmd == done1) { if (now() > tend) DIE("port enable did not complete"); usleep(5000); }
			for (auto b : outb) { b->nFilledLen = 0; if ((e = OMX_FillThisBuffer(H, b))) LOG("FTB: 0x%x", e); }
			continue;
		}
		pthread_mutex_lock(&g.m);
		while (g.free_in.empty() && g.done_out.empty() && !g.eos && !g.errors && g.port_settings == handled_settings) {
			struct timeval tv; struct timespec ts; gettimeofday(&tv, NULL);
			ts.tv_sec = tv.tv_sec + 5; ts.tv_nsec = tv.tv_usec * 1000;
			if (pthread_cond_timedwait(&g.c, &g.m, &ts) == ETIMEDOUT) {
				pthread_mutex_unlock(&g.m);
				DIE("stalled: %u fed, %u frames out, port settings %d", fed, frames, g.port_settings);
			}
		}
		std::vector<OMX_BUFFERHEADERTYPE *> fin, fout;
		fin.swap(g.free_in); fout.swap(g.done_out);
		pthread_mutex_unlock(&g.m);
		for (auto b : fout) {
			if (b->nFilledLen) {
				if (!frames) tfirst = now() - t0;
				frames++;
				const uint8_t *p = b->pBuffer + b->nOffset;
				if (frames <= 3 || frames % 50 == 0)
					LOG("frame %u: %u B at %p ts %lld flags 0x%x adler %08x", frames, (unsigned)b->nFilledLen, p,
					    (long long)b->nTimeStamp, (unsigned)b->nFlags, adler(p, b->nFilledLen));
				if (frames <= 2)
					dump_private(b);
				if (out) fwrite(p, 1, b->nFilledLen, out);
			}
			if (b->nFlags & OMX_BUFFERFLAG_EOS) { g.eos = 1; break; }
			b->nFilledLen = 0; b->nFlags = 0;
			if ((e = OMX_FillThisBuffer(H, b))) LOG("FTB: 0x%x", e);
		}
		for (auto b : fin) {
			if (sent_eos) continue;
			bool last = next >= units.size() || (maxframes && fed >= (unsigned)maxframes + ncfg);
			if (last) {
				b->nFilledLen = 0; b->nOffset = 0; b->nFlags = OMX_BUFFERFLAG_EOS; b->nTimeStamp = 0;
				sent_eos = true;
			} else {
				Unit &x = units[next++];
				if (x.len > b->nAllocLen) DIE("unit %zu of %zu B larger than the input buffer (%u)", next - 1, x.len, (unsigned)b->nAllocLen);
				memcpy(b->pBuffer, data.data() + x.off, x.len);
				b->nFilledLen = x.len; b->nOffset = 0;
				b->nFlags = (x.config ? OMX_BUFFERFLAG_CODECCONFIG : 0) | OMX_BUFFERFLAG_ENDOFFRAME;
				b->nTimeStamp = (OMX_TICKS)(fed - (x.config ? 0 : ncfg)) * 33333;
				fed++;
			}
			if ((e = OMX_EmptyThisBuffer(H, b))) LOG("ETB: 0x%x", e);
		}
	}
	double dt = now() - t0;
	unsigned long c1 = cpu_ticks(); unsigned long long tot1, busy1 = sys_busy(&tot1);
	long hz = sysconf(_SC_CLK_TCK);
	LOG("RESULT %s %ux%u: %u frames in %.2f s = %.1f fps (first frame after %.0f ms); vdectest CPU %.2f s (%.0f %%); "
	    "system busy %.0f %%; errors %d",
	    name, (unsigned)pout.format.video.nFrameWidth, (unsigned)pout.format.video.nFrameHeight, frames, dt,
	    frames / dt, tfirst * 1000, (double)(c1 - c0) / hz, 100.0 * (c1 - c0) / hz / dt,
	    tot1 > tot0 ? 100.0 * (busy1 - busy0) / (tot1 - tot0) : 0.0, g.errors);
	if (out) fclose(out);

	set_state(H, OMX_StateIdle);
	set_state(H, OMX_StateLoaded, free_buffers);
	deinit(H);
	return g.errors ? 2 : 0;
}
