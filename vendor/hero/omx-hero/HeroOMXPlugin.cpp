/*
 * libstagefrighthw for the HTC Hero (hero-art, VIDEO-ENC.md): Android 7.1's vendor OMX plugin for the stock ROM's
 * Qualcomm OMX components, which run the MSM7200A's video codecs on the ADSP:
 *   libOmxVidEnc.so   OMX.qcom.video.encoder.mpeg4 / .h263  (ADSP VIDEOENCTASK through libmm-adspsvc.so)
 *   libOmxH264Dec.so  OMX.qcom.video.decoder.avc             (ADSP VIDEOTASK)
 *   libOmxMpeg4Dec.so OMX.qcom.video.decoder.mpeg4 / .h263
 * The components are HTC's files from the user's own phone (hero-vendor), never built or shipped here.
 *
 * Each component is a C++ object (qc_omx_component) made by the library's get_omx_component_factory_fn; the stock
 * OMX core (libOmxCore.so) wraps it in an OMX_COMPONENTTYPE (qc_omx_create_component_wrapper, qc_omx_component_init,
 * qc_omx_component_set_callbacks, qc_omx_component_deinit). This plugin uses those four functions but keeps its own
 * component table (the core's table has no MPEG-4/H.263 decoder) and never calls OMX_GetHandle.
 *
 * Between Android 7.1's OMX node and the component sits a thin shim (an OMX_COMPONENTTYPE of our own that forwards
 * every call and callback), so the 2009 components can be adapted to what ACodec asks without touching them:
 *  - SetParameter(OMX_IndexParamVideoPortFormat) is not implemented by the encoder (it returns
 *    OMX_ErrorUnsupportedIndex): the shim accepts it when the request matches the port's current format, and otherwise
 *    applies it through OMX_IndexParamPortDefinition.
 *  - hero.omx.trace=1 logs every call with its result.
 * Libraries load from /system/lib, or from hero.omx.libdir (development: copies in /data/local/tmp/omx); a component's
 * library is closed when its last instance goes (the stock core did the same; the encoder is a singleton).
 */
#define LOG_TAG "HeroOMX"
#include <dlfcn.h>
#include <pthread.h>
#include <string.h>
#include <stdlib.h>

#include <cutils/properties.h>
#include <log/log.h>
#include <media/hardware/OMXPluginBase.h>
#include <OMX_Component.h>
#include <OMX_Video.h>

#include "VdecWindow.h"

namespace android {

struct Lib {
	const char *file;
	const char *deps[2];	/* loaded first, by full path (their sonames then satisfy the component's NEEDED) */
	void *h;
	void *dep_h[2];
	int users;
};

static Lib kLibs[] = {
	{ "libOmxVidEnc.so", { "libmm-adspsvc.so", nullptr }, nullptr, { nullptr, nullptr }, 0 },
	{ "libOmxH264Dec.so", { "libmm-adspsvc.so", nullptr }, nullptr, { nullptr, nullptr }, 0 },
	{ "libOmxMpeg4Dec.so", { "libmm-adspsvc.so", nullptr }, nullptr, { nullptr, nullptr }, 0 },
};

struct Entry {
	const char *name;
	const char *role;
	Lib *lib;
	bool encoder;
};

static const Entry kComponents[] = {
	{ "OMX.qcom.video.encoder.mpeg4", "video_encoder.mpeg4", &kLibs[0], true },
	{ "OMX.qcom.video.encoder.h263", "video_encoder.h263", &kLibs[0], true },
	{ "OMX.qcom.video.decoder.avc", "video_decoder.avc", &kLibs[1], false },
	{ "OMX.qcom.video.decoder.mpeg4", "video_decoder.mpeg4", &kLibs[2], false },
	{ "OMX.qcom.video.decoder.h263", "video_decoder.h263", &kLibs[2], false },
};
static const size_t kNumComponents = sizeof(kComponents) / sizeof(kComponents[0]);

/* libOmxCore.so's wrapper (stock, Android 2.1 era; plain C ABI) */
typedef void *(*factory_fn)(void);
typedef OMX_COMPONENTTYPE *(*wrap_fn)(OMX_PTR obj);
typedef OMX_ERRORTYPE (*init_fn)(OMX_HANDLETYPE h, OMX_STRING name);
typedef OMX_ERRORTYPE (*setcb_fn)(OMX_HANDLETYPE h, OMX_CALLBACKTYPE *cb, OMX_PTR app);
typedef OMX_ERRORTYPE (*deinit_fn)(OMX_HANDLETYPE h);

static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static void *gCore;
static wrap_fn gWrap;
static init_fn gInit;
static setcb_fn gSetCb;
static deinit_fn gDeinit;

static void lib_path(char *out, size_t n, const char *file)
{
	char dir[PROPERTY_VALUE_MAX];

	property_get("hero.omx.libdir", dir, "/system/lib");
	snprintf(out, n, "%s/%s", dir, file);
}

static void *open_lib(const char *file)
{
	char p[PATH_MAX];
	void *h;

	lib_path(p, sizeof(p), file);
	h = dlopen(p, RTLD_NOW);
	if (!h)
		ALOGE("dlopen %s: %s", p, dlerror());
	return h;
}

static bool load_core_locked(void)
{
	if (gCore)
		return true;
	gCore = open_lib("libOmxCore.so");
	if (!gCore)
		return false;
	gWrap = (wrap_fn)dlsym(gCore, "qc_omx_create_component_wrapper");
	gInit = (init_fn)dlsym(gCore, "qc_omx_component_init");
	gSetCb = (setcb_fn)dlsym(gCore, "qc_omx_component_set_callbacks");
	gDeinit = (deinit_fn)dlsym(gCore, "qc_omx_component_deinit");
	if (!gWrap || !gInit || !gSetCb || !gDeinit) {
		ALOGE("libOmxCore.so: wrapper functions missing");
		dlclose(gCore);
		gCore = nullptr;
		return false;
	}
	return true;
}

static bool lib_get_locked(Lib *l)
{
	int i;

	if (l->users++ > 0)
		return true;
	for (i = 0; i < 2 && l->deps[i]; i++) {
		l->dep_h[i] = open_lib(l->deps[i]);
		if (!l->dep_h[i])
			goto fail;
	}
	l->h = open_lib(l->file);
	if (l->h)
		return true;
fail:
	for (i = 0; i < 2; i++)
		if (l->dep_h[i]) {
			dlclose(l->dep_h[i]);
			l->dep_h[i] = nullptr;
		}
	l->users--;
	return false;
}

static void lib_put_locked(Lib *l)
{
	int i;

	if (--l->users > 0)
		return;
	dlclose(l->h);
	l->h = nullptr;
	for (i = 1; i >= 0; i--)
		if (l->dep_h[i]) {
			dlclose(l->dep_h[i]);
			l->dep_h[i] = nullptr;
		}
}

/* ---------------- the shim component ---------------- */
struct Shim {
	OMX_COMPONENTTYPE outer;	/* first: the handle Android holds */
	OMX_COMPONENTTYPE *inner;	/* the stock component (inside its C++ object) */
	OMX_CALLBACKTYPE cb;		/* Android's callbacks */
	OMX_PTR app;
	const Entry *e;
	bool trace;
	OMX_U32 in_framerate;		/* encoder: the input port's xFramerate (Q16), from ACodec's port definition */
	VdecWindow *vw;			/* decoders: native-window output (VdecWindow.cpp, VIDEO-DEC.md); encoders NULL */
	/* MPEG-4 encoder: the first output buffer carries the VOS/VOL headers in front of the first VOP; Android's MP4
	 * writer needs them as a separate codec-config buffer (csd-0), so the frame part waits in stash for the next
	 * buffer Android returns (split_csd, deliver_stash) */
	bool csd_done;
	pthread_mutex_t slock;
	uint8_t *stash;
	OMX_U32 stash_len, stash_flags;
	OMX_TICKS stash_ts;
	/* output buffers the component finished while the held-back frame waited: reported after it, in order (the MP4
	 * writer stops on a timestamp going backwards, venc-k8) */
	OMX_BUFFERHEADERTYPE *held[16];
	unsigned held_n;
	/* encoders: the stock component reports Idle as soon as its INPUT port is populated and from then on refuses
	 * GetParameter (only allowed in Loaded), while ACodec is still allocating the output buffers (venc-k2: "we must
	 * be in the loaded state", start failed). So the port definitions are cached (returned when the component
	 * refuses), and the Idle completion is held until both ports have their buffers (enc_idle_*). */
	OMX_PARAM_PORTDEFINITIONTYPE def[2];
	bool def_ok[2];
	OMX_U32 nbuf[2];
	bool to_idle, idle_held;
};

static OMX_CALLBACKTYPE gInnerCb;	/* ours, given to the stock component with the Shim as its app data */

#define S(h) ((Shim *)(h))
#define T(s, fmt, ...) do { if ((s)->trace) ALOGI("%s " fmt, (s)->e->name + 15, ##__VA_ARGS__); } while (0)

static void cache_def(Shim *s, const OMX_PARAM_PORTDEFINITIONTYPE *d)
{
	if (d->nPortIndex < 2 && d->nSize >= sizeof(*d)) {
		s->def[d->nPortIndex] = *d;
		s->def_ok[d->nPortIndex] = true;
	}
}

static bool ports_populated(const Shim *s)
{
	return s->def_ok[0] && s->def_ok[1] && s->nbuf[0] >= s->def[0].nBufferCountActual &&
	       s->nbuf[1] >= s->def[1].nBufferCountActual;
}

struct HeldEvent {
	Shim *s;
};

static void *held_idle_thread(void *arg)
{
	Shim *s = ((HeldEvent *)arg)->s;

	delete (HeldEvent *)arg;
	ALOGI("%s: Idle reported now that both ports are populated", s->e->name);
	s->cb.EventHandler(&s->outer, s->app, OMX_EventCmdComplete, OMX_CommandStateSet, OMX_StateIdle, nullptr);
	return nullptr;
}

/* after a buffer was added: report a held Idle completion once both ports are populated (from another thread, not
 * inside AllocateBuffer) */
static void enc_idle_check(Shim *s)
{
	pthread_t t;
	bool go;

	pthread_mutex_lock(&s->slock);
	go = s->idle_held && ports_populated(s);
	if (go)
		s->idle_held = s->to_idle = false;
	pthread_mutex_unlock(&s->slock);
	if (go && !pthread_create(&t, nullptr, held_idle_thread, new HeldEvent{ s }))
		pthread_detach(t);
}

static OMX_ERRORTYPE inner_event(OMX_HANDLETYPE, OMX_PTR app, OMX_EVENTTYPE ev, OMX_U32 d1, OMX_U32 d2, OMX_PTR data)
{
	Shim *s = S(app);

	T(s, "event %d %u %u", ev, d1, d2);
	if (s->e->encoder && ev == OMX_EventCmdComplete && d1 == OMX_CommandStateSet && d2 == OMX_StateIdle) {
		bool hold;

		pthread_mutex_lock(&s->slock);
		hold = s->to_idle && !ports_populated(s);
		if (hold)
			s->idle_held = true;
		else
			s->to_idle = false;
		pthread_mutex_unlock(&s->slock);
		if (hold) {
			ALOGI("%s: Idle completion held: %u/%u input and %u/%u output buffers", s->e->name, s->nbuf[0],
			      s->def[0].nBufferCountActual, s->nbuf[1], s->def[1].nBufferCountActual);
			return OMX_ErrorNone;
		}
	}
	if (s->vw)
		vdw_inner_event(s->vw, ev, d1, d2);
	OMX_ERRORTYPE r = s->cb.EventHandler(&s->outer, s->app, ev, d1, d2, data);
	T(s, "event %d %u %u delivered: 0x%x", ev, d1, d2, r);
	return r;
}

static OMX_ERRORTYPE inner_ebd(OMX_HANDLETYPE, OMX_PTR app, OMX_BUFFERHEADERTYPE *b)
{
	Shim *s = S(app);

	T(s, "EBD %p", b);
	return s->cb.EmptyBufferDone(&s->outer, s->app, b);
}

static bool is_mpeg4_encoder(const Shim *s) { return s->e->encoder && strstr(s->e->name, "mpeg4"); }

/* first MPEG-4 output: headers (start code not a VOP, 00 00 01 B6) before the first VOP -> report the headers as
 * OMX_BUFFERFLAG_CODECCONFIG in this buffer and keep the VOP for the next one */
static void split_csd(Shim *s, OMX_BUFFERHEADERTYPE *b)
{
	const uint8_t *d = b->pBuffer + b->nOffset;
	OMX_U32 n = b->nFilledLen, k;

	s->csd_done = true;
	if (n < 4 || (b->nFlags & OMX_BUFFERFLAG_CODECCONFIG) || d[0] || d[1] || d[2] != 1 || d[3] == 0xb6) {
		ALOGI("%s: first output (%u bytes, flags 0x%x, starts %02x%02x%02x%02x) left as it is", s->e->name, n,
		      b->nFlags, n > 0 ? d[0] : 0, n > 1 ? d[1] : 0, n > 2 ? d[2] : 0, n > 3 ? d[3] : 0);
		return;
	}
	for (k = 4; k + 4 <= n; k++)
		if (!d[k] && !d[k + 1] && d[k + 2] == 1 && d[k + 3] == 0xb6)
			break;
	if (k + 4 > n) {
		b->nFlags |= OMX_BUFFERFLAG_CODECCONFIG;
		ALOGI("%s: first output is headers only (%u bytes): codec config", s->e->name, n);
		return;
	}
	pthread_mutex_lock(&s->slock);
	s->stash = (uint8_t *)malloc(n - k);
	if (s->stash) {
		memcpy(s->stash, d + k, n - k);
		s->stash_len = n - k;
		s->stash_flags = b->nFlags;
		s->stash_ts = b->nTimeStamp;
		b->nFilledLen = k;
		b->nFlags = OMX_BUFFERFLAG_CODECCONFIG | OMX_BUFFERFLAG_ENDOFFRAME;
	}
	pthread_mutex_unlock(&s->slock);
	ALOGI("%s: first output split: %u bytes of headers (codec config), %u bytes of frame held back", s->e->name, k,
	      n - k);
}

struct StashDone {
	Shim *s;
	OMX_BUFFERHEADERTYPE *b;
};

static void *stash_done_thread(void *arg)
{
	StashDone *sd = (StashDone *)arg;
	Shim *s = sd->s;

	s->cb.FillBufferDone(&s->outer, s->app, sd->b);
	delete sd;
	for (;;) {
		OMX_BUFFERHEADERTYPE *b = nullptr;

		pthread_mutex_lock(&s->slock);
		if (s->held_n) {
			b = s->held[0];
			memmove(s->held, s->held + 1, --s->held_n * sizeof(s->held[0]));
		}
		pthread_mutex_unlock(&s->slock);
		if (!b)
			break;
		s->cb.FillBufferDone(&s->outer, s->app, b);
	}
	return nullptr;
}

/* Android returned an output buffer while a held-back frame waits: fill it with that frame and report it (from
 * another thread: FillBufferDone must not run inside FillThisBuffer) */
static bool deliver_stash(Shim *s, OMX_BUFFERHEADERTYPE *b)
{
	pthread_t t;
	StashDone *sd;

	pthread_mutex_lock(&s->slock);
	if (!s->stash || b->nAllocLen < s->stash_len) {
		pthread_mutex_unlock(&s->slock);
		return false;
	}
	memcpy(b->pBuffer, s->stash, s->stash_len);
	b->nOffset = 0;
	b->nFilledLen = s->stash_len;
	b->nFlags = s->stash_flags;
	b->nTimeStamp = s->stash_ts;
	free(s->stash);
	s->stash = nullptr;
	pthread_mutex_unlock(&s->slock);
	sd = new StashDone{ s, b };
	if (pthread_create(&t, nullptr, stash_done_thread, sd)) {
		delete sd;
		return false;
	}
	pthread_detach(t);
	return true;
}

static OMX_ERRORTYPE inner_fbd(OMX_HANDLETYPE, OMX_PTR app, OMX_BUFFERHEADERTYPE *b)
{
	Shim *s = S(app);

	if (is_mpeg4_encoder(s) && !s->csd_done && b->nFilledLen > 0)
		split_csd(s, b);
	else if (is_mpeg4_encoder(s)) {
		bool hold;

		pthread_mutex_lock(&s->slock);
		hold = (s->stash || s->held_n) && s->held_n < 16;
		if (hold)
			s->held[s->held_n++] = b;
		pthread_mutex_unlock(&s->slock);
		if (hold) {
			T(s, "FBD %p held until the first frame is out", b);
			return OMX_ErrorNone;
		}
	}

	T(s, "FBD %p len %u flags 0x%x ts %lld", b, b->nFilledLen, b->nFlags, (long long)b->nTimeStamp);
	if (s->vw && vdw_inner_fbd(s->vw, b))
		return OMX_ErrorNone;
	return s->cb.FillBufferDone(&s->outer, s->app, b);
}

/* VdecWindow's way to hand a window buffer back to Android */
static OMX_ERRORTYPE shim_client_fbd(void *ctx, OMX_BUFFERHEADERTYPE *b)
{
	Shim *s = S(ctx);

	return s->cb.FillBufferDone(&s->outer, s->app, b);
}

static OMX_ERRORTYPE get_version(OMX_HANDLETYPE h, OMX_STRING name, OMX_VERSIONTYPE *cv, OMX_VERSIONTYPE *sv,
				 OMX_UUIDTYPE *uuid)
{
	return S(h)->inner->GetComponentVersion(S(h)->inner, name, cv, sv, uuid);
}

static OMX_ERRORTYPE send_command(OMX_HANDLETYPE h, OMX_COMMANDTYPE cmd, OMX_U32 p, OMX_PTR data)
{
	if (S(h)->vw)
		vdw_send_command(S(h)->vw, cmd, p);
	if (S(h)->e->encoder && cmd == OMX_CommandStateSet && p == OMX_StateIdle) {
		pthread_mutex_lock(&S(h)->slock);
		S(h)->to_idle = true;
		S(h)->idle_held = false;
		pthread_mutex_unlock(&S(h)->slock);
	}
	OMX_ERRORTYPE r = S(h)->inner->SendCommand(S(h)->inner, cmd, p, data);

	T(S(h), "SendCommand %d %u -> 0x%x", cmd, p, r);
	return r;
}

/* Get{Parameter,Config} on a 2009 component: it gets a zeroed scratch copy at least 1 KB long (its structures may be
 * longer than Android's) and only the caller's nSize bytes come back, with the caller's nSize. The encoder rewrote
 * nSize in OMX_IndexParamVideoErrorCorrection, and Android's IOMX then refused ACodec's SetParameter with that struct
 * as larger than its buffer (NOT_ENOUGH_DATA, "configureCodec returning error -61", venc-k3). */
static OMX_ERRORTYPE inner_get(Shim *s, bool config, OMX_INDEXTYPE i, OMX_PTR p)
{
	OMX_U32 n = p ? *(OMX_U32 *)p : 0, cap;
	OMX_ERRORTYPE r;
	uint8_t *tmp;

	if (!p || n < 8 || n > 65536)
		return config ? s->inner->GetConfig(s->inner, i, p) : s->inner->GetParameter(s->inner, i, p);
	cap = n < 1024 ? 1024 : n;
	tmp = (uint8_t *)calloc(1, cap);
	if (!tmp)
		return OMX_ErrorInsufficientResources;
	memcpy(tmp, p, n);
	r = config ? s->inner->GetConfig(s->inner, i, tmp) : s->inner->GetParameter(s->inner, i, tmp);
	if (*(OMX_U32 *)tmp != n)
		T(s, "Get%s 0x%x: the component set nSize %u (Android's %u)", config ? "Config" : "Parameter", i,
		  *(OMX_U32 *)tmp, n);
	memcpy(p, tmp, n);
	*(OMX_U32 *)p = n;
	free(tmp);
	return r;
}

static OMX_ERRORTYPE get_parameter(OMX_HANDLETYPE h, OMX_INDEXTYPE i, OMX_PTR p)
{
	OMX_ERRORTYPE r;

	if (S(h)->vw && vdw_get_parameter(S(h)->vw, i, p, &r)) {
		T(S(h), "GetParameter 0x%x -> 0x%x (window)", i, r);
		return r;
	}
	r = inner_get(S(h), false, i, p);
	if (S(h)->e->encoder && i == OMX_IndexParamPortDefinition && p) {
		OMX_PARAM_PORTDEFINITIONTYPE *d = (OMX_PARAM_PORTDEFINITIONTYPE *)p;

		if (r == OMX_ErrorNone)
			cache_def(S(h), d);
		else if (r == OMX_ErrorIncorrectStateOperation && d->nPortIndex < 2 && S(h)->def_ok[d->nPortIndex] &&
			 d->nSize >= sizeof(*d)) {
			OMX_VERSIONTYPE v = d->nVersion;

			*d = S(h)->def[d->nPortIndex];
			d->nVersion = v;
			r = OMX_ErrorNone;
			T(S(h), "GetParameter port definition %u from the cache", d->nPortIndex);
		}
	}

	T(S(h), "GetParameter 0x%x -> 0x%x", i, r);
	return r;
}

/* OMX_IndexParamVideoPortFormat for a component that has no setter for it */
static OMX_ERRORTYPE set_port_format(Shim *s, const OMX_VIDEO_PARAM_PORTFORMATTYPE *f)
{
	OMX_PARAM_PORTDEFINITIONTYPE def;
	OMX_ERRORTYPE r;

	memset(&def, 0, sizeof(def));
	def.nSize = sizeof(def);
	def.nVersion = f->nVersion;
	def.nPortIndex = f->nPortIndex;
	r = s->inner->GetParameter(s->inner, OMX_IndexParamPortDefinition, &def);
	if (r != OMX_ErrorNone)
		return r;
	if (def.format.video.eColorFormat == f->eColorFormat &&
	    def.format.video.eCompressionFormat == f->eCompressionFormat)
		return OMX_ErrorNone;
	def.format.video.eColorFormat = f->eColorFormat;
	def.format.video.eCompressionFormat = f->eCompressionFormat;
	r = s->inner->SetParameter(s->inner, OMX_IndexParamPortDefinition, &def);
	ALOGI("%s: port %u format (color %d, coding %d) set through the port definition: 0x%x", s->e->name,
	      f->nPortIndex, f->eColorFormat, f->eCompressionFormat, r);
	return r;
}

static OMX_ERRORTYPE set_parameter(OMX_HANDLETYPE h, OMX_INDEXTYPE i, OMX_PTR p)
{
	Shim *s = S(h);
	OMX_ERRORTYPE r;

	if (s->vw && vdw_set_parameter(s->vw, i, p, &r)) {
		T(s, "SetParameter 0x%x -> 0x%x (window)", i, r);
		return r;
	}
	if (s->e->encoder && i == OMX_IndexParamPortDefinition && p) {
		OMX_PARAM_PORTDEFINITIONTYPE *d = (OMX_PARAM_PORTDEFINITIONTYPE *)p;

		/* The encoder takes its frame rate from the OUTPUT port's xFramerate (the last port definition, video port
		 * format or OMX_IndexConfigVideoFramerate wins) and divides by it at Idle; ACodec sets the rate on the input
		 * port and 0 on the output port, which crashed it (SIGFPE in venci_init_encoder, s2). Carry it over. */
		if (d->nPortIndex == 0 && d->format.video.xFramerate)
			s->in_framerate = d->format.video.xFramerate;
		if (d->nPortIndex == 1 && !d->format.video.xFramerate) {
			d->format.video.xFramerate = s->in_framerate ? s->in_framerate : 15 << 16;
			T(s, "output port xFramerate 0 -> 0x%x", d->format.video.xFramerate);
		}
	}
	if (is_mpeg4_encoder(s) && i == OMX_IndexParamVideoMpeg4 && p) {
		OMX_VIDEO_PARAM_MPEG4TYPE *m = (OMX_VIDEO_PARAM_MPEG4TYPE *)p;
		OMX_U32 fps = s->in_framerate ? s->in_framerate >> 16 : 15;

		/* The rate control divides the I-frame period (in frames) by nTimeIncRes: ACodec's 1000 made it 0 and the
		 * next division by it crashed (SIGFPE in rc_set_config_mp4, venc-k7; the stock recorder used the frame
		 * rate). One tick per frame is a valid VOP time base. */
		if (fps && m->nTimeIncRes != fps) {
			T(s, "MPEG-4 nTimeIncRes %u -> %u", m->nTimeIncRes, fps);
			m->nTimeIncRes = fps;
		}
	}
	if (s->e->encoder && i == OMX_IndexParamVideoPortFormat && p) {
		OMX_VIDEO_PARAM_PORTFORMATTYPE *f = (OMX_VIDEO_PARAM_PORTFORMATTYPE *)p;

		if (f->nPortIndex == 1 && !f->xFramerate && s->in_framerate)
			f->xFramerate = s->in_framerate;
	}
	r = s->inner->SetParameter(s->inner, i, p);

	/* The encoder's rate control takes the I-frame period from its H.263 parameters (nPFrames + 1) for both codecs
	 * and divides it by the frame rate; for MPEG-4 those keep their default and the period came out 0 (SIGFPE in
	 * rc_set_config_mp4, venc-k1). Mirror the MPEG-4 nPFrames into the H.263 parameters. */
	if (r == OMX_ErrorNone && is_mpeg4_encoder(s) && i == OMX_IndexParamVideoMpeg4 && p) {
		const OMX_VIDEO_PARAM_MPEG4TYPE *m = (const OMX_VIDEO_PARAM_MPEG4TYPE *)p;
		OMX_VIDEO_PARAM_H263TYPE h;
		OMX_ERRORTYPE r2;

		memset(&h, 0, sizeof(h));
		h.nSize = sizeof(h);
		h.nVersion = m->nVersion;
		h.nPortIndex = m->nPortIndex;
		r2 = s->inner->GetParameter(s->inner, OMX_IndexParamVideoH263, &h);
		if (r2 == OMX_ErrorNone) {
			h.nPFrames = m->nPFrames;
			r2 = s->inner->SetParameter(s->inner, OMX_IndexParamVideoH263, &h);
		}
		ALOGI("%s: I-frame period %u frames mirrored into the H.263 parameters: 0x%x", s->e->name, m->nPFrames + 1,
		      r2);
	}
	if (r == OMX_ErrorUnsupportedIndex && i == OMX_IndexParamVideoPortFormat && p)
		r = set_port_format(s, (const OMX_VIDEO_PARAM_PORTFORMATTYPE *)p);
	if (r == OMX_ErrorNone && s->e->encoder && i == OMX_IndexParamPortDefinition && p)
		cache_def(s, (const OMX_PARAM_PORTDEFINITIONTYPE *)p);
	T(s, "SetParameter 0x%x -> 0x%x", i, r);
	return r;
}

static OMX_ERRORTYPE get_config(OMX_HANDLETYPE h, OMX_INDEXTYPE i, OMX_PTR p)
{
	OMX_ERRORTYPE r = inner_get(S(h), true, i, p);

	T(S(h), "GetConfig 0x%x -> 0x%x", i, r);
	return r;
}

static OMX_ERRORTYPE set_config(OMX_HANDLETYPE h, OMX_INDEXTYPE i, OMX_PTR p)
{
	OMX_ERRORTYPE r = S(h)->inner->SetConfig(S(h)->inner, i, p);

	T(S(h), "SetConfig 0x%x -> 0x%x", i, r);
	return r;
}

static OMX_ERRORTYPE get_extension_index(OMX_HANDLETYPE h, OMX_STRING name, OMX_INDEXTYPE *i)
{
	OMX_ERRORTYPE r;

	if (S(h)->vw && vdw_get_extension_index(S(h)->vw, name, i, &r)) {
		T(S(h), "GetExtensionIndex %s -> 0x%x (window)", name, r);
		return r;
	}
	r = S(h)->inner->GetExtensionIndex(S(h)->inner, name, i);

	T(S(h), "GetExtensionIndex %s -> 0x%x", name, r);
	return r;
}

static OMX_ERRORTYPE get_state(OMX_HANDLETYPE h, OMX_STATETYPE *st)
{
	return S(h)->inner->GetState(S(h)->inner, st);
}

static OMX_ERRORTYPE tunnel_request(OMX_HANDLETYPE, OMX_U32, OMX_HANDLETYPE, OMX_U32, OMX_TUNNELSETUPTYPE *)
{
	return OMX_ErrorNotImplemented;
}

static OMX_ERRORTYPE use_buffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE **b, OMX_U32 port, OMX_PTR app, OMX_U32 n,
				OMX_U8 *buf)
{
	OMX_ERRORTYPE r = S(h)->inner->UseBuffer(S(h)->inner, b, port, app, n, buf);

	T(S(h), "UseBuffer port %u %u bytes -> 0x%x", port, n, r);
	if (r == OMX_ErrorNone && S(h)->e->encoder && port < 2) {
		S(h)->nbuf[port]++;
		enc_idle_check(S(h));
	}
	return r;
}

static OMX_ERRORTYPE allocate_buffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE **b, OMX_U32 port, OMX_PTR app, OMX_U32 n)
{
	OMX_ERRORTYPE r = S(h)->inner->AllocateBuffer(S(h)->inner, b, port, app, n);

	T(S(h), "AllocateBuffer port %u %u bytes -> 0x%x %p", port, n, r, r == OMX_ErrorNone ? (*b)->pBuffer : nullptr);
	if (r == OMX_ErrorNone && S(h)->e->encoder && port < 2) {
		S(h)->nbuf[port]++;
		enc_idle_check(S(h));
	}
	return r;
}

static OMX_ERRORTYPE free_buffer(OMX_HANDLETYPE h, OMX_U32 port, OMX_BUFFERHEADERTYPE *b)
{
	OMX_ERRORTYPE r;

	if (S(h)->vw && vdw_free_buffer(S(h)->vw, port, b, &r)) {
		T(S(h), "FreeBuffer port %u %p -> 0x%x (window)", port, b, r);
		return r;
	}
	r = S(h)->inner->FreeBuffer(S(h)->inner, port, b);
	if (r == OMX_ErrorNone && S(h)->e->encoder && port < 2 && S(h)->nbuf[port])
		S(h)->nbuf[port]--;

	T(S(h), "FreeBuffer port %u %p -> 0x%x", port, b, r);
	return r;
}

static OMX_ERRORTYPE empty_this_buffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE *b)
{
	OMX_ERRORTYPE r = S(h)->inner->EmptyThisBuffer(S(h)->inner, b);

	T(S(h), "ETB %p len %u flags 0x%x ts %lld -> 0x%x", b, b->nFilledLen, b->nFlags, (long long)b->nTimeStamp, r);
	return r;
}

static OMX_ERRORTYPE fill_this_buffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE *b)
{
	OMX_ERRORTYPE r;

	if (S(h)->vw && vdw_fill_this_buffer(S(h)->vw, b, &r)) {
		T(S(h), "FTB %p -> 0x%x (window)", b, r);
		return r;
	}
	if (S(h)->stash && deliver_stash(S(h), b)) {
		T(S(h), "FTB %p: the held-back first frame", b);
		return OMX_ErrorNone;
	}
	r = S(h)->inner->FillThisBuffer(S(h)->inner, b);

	T(S(h), "FTB %p -> 0x%x", b, r);
	return r;
}

static OMX_ERRORTYPE set_callbacks(OMX_HANDLETYPE h, OMX_CALLBACKTYPE *cb, OMX_PTR app)
{
	if (!cb)
		return OMX_ErrorBadParameter;
	S(h)->cb = *cb;
	S(h)->app = app;
	return OMX_ErrorNone;
}

static OMX_ERRORTYPE deinit(OMX_HANDLETYPE)
{
	return OMX_ErrorNone;	/* destroyComponentInstance does it */
}

static OMX_ERRORTYPE use_egl_image(OMX_HANDLETYPE, OMX_BUFFERHEADERTYPE **, OMX_U32, OMX_PTR, void *)
{
	return OMX_ErrorNotImplemented;
}

static OMX_ERRORTYPE role_enum(OMX_HANDLETYPE h, OMX_U8 *role, OMX_U32 i)
{
	if (i > 0)
		return OMX_ErrorNoMore;
	strlcpy((char *)role, S(h)->e->role, OMX_MAX_STRINGNAME_SIZE);
	return OMX_ErrorNone;
}

/* ---------------- the plugin ---------------- */
struct HeroOMXPlugin : public OMXPluginBase {
	OMX_ERRORTYPE makeComponentInstance(const char *name, const OMX_CALLBACKTYPE *callbacks, OMX_PTR appData,
					    OMX_COMPONENTTYPE **component) override;
	OMX_ERRORTYPE destroyComponentInstance(OMX_COMPONENTTYPE *component) override;
	OMX_ERRORTYPE enumerateComponents(OMX_STRING name, size_t size, OMX_U32 index) override;
	OMX_ERRORTYPE getRolesOfComponent(const char *name, Vector<String8> *roles) override;
};

static const Entry *find(const char *name)
{
	for (size_t i = 0; i < kNumComponents; i++)
		if (!strcmp(kComponents[i].name, name))
			return &kComponents[i];
	return nullptr;
}

OMX_ERRORTYPE HeroOMXPlugin::makeComponentInstance(const char *name, const OMX_CALLBACKTYPE *callbacks,
						   OMX_PTR appData, OMX_COMPONENTTYPE **component)
{
	const Entry *e = find(name);
	factory_fn factory;
	OMX_COMPONENTTYPE *inner;
	OMX_ERRORTYPE r;
	void *obj;
	Shim *s;

	*component = nullptr;
	if (!e)
		return OMX_ErrorInvalidComponentName;
	pthread_mutex_lock(&gLock);
	if (!load_core_locked() || !lib_get_locked(e->lib)) {
		pthread_mutex_unlock(&gLock);
		return OMX_ErrorComponentNotFound;
	}
	factory = (factory_fn)dlsym(e->lib->h, "get_omx_component_factory_fn");
	obj = factory ? factory() : nullptr;
	if (!obj) {
		ALOGE("%s: %s has no component factory", name, e->lib->file);
		lib_put_locked(e->lib);
		pthread_mutex_unlock(&gLock);
		return OMX_ErrorInsufficientResources;
	}
	inner = gWrap(obj);
	r = gInit(inner, (OMX_STRING)name);
	if (r != OMX_ErrorNone) {
		ALOGE("%s: component_init failed: 0x%x", name, r);
		gDeinit(inner);
		lib_put_locked(e->lib);
		pthread_mutex_unlock(&gLock);
		return r;
	}
	s = (Shim *)calloc(1, sizeof(*s));
	pthread_mutex_init(&s->slock, nullptr);
	s->inner = inner;
	s->e = e;
	s->cb = *callbacks;
	s->app = appData;
	s->trace = property_get_bool("hero.omx.trace", false);
	if (!e->encoder)
		s->vw = vdw_create(inner, e->name, shim_client_fbd, s);
	s->outer.nSize = sizeof(OMX_COMPONENTTYPE);
	s->outer.nVersion = inner->nVersion;
	s->outer.pComponentPrivate = s;
	s->outer.GetComponentVersion = get_version;
	s->outer.SendCommand = send_command;
	s->outer.GetParameter = get_parameter;
	s->outer.SetParameter = set_parameter;
	s->outer.GetConfig = get_config;
	s->outer.SetConfig = set_config;
	s->outer.GetExtensionIndex = get_extension_index;
	s->outer.GetState = get_state;
	s->outer.ComponentTunnelRequest = tunnel_request;
	s->outer.UseBuffer = use_buffer;
	s->outer.AllocateBuffer = allocate_buffer;
	s->outer.FreeBuffer = free_buffer;
	s->outer.EmptyThisBuffer = empty_this_buffer;
	s->outer.FillThisBuffer = fill_this_buffer;
	s->outer.SetCallbacks = set_callbacks;
	s->outer.ComponentDeInit = deinit;
	s->outer.UseEGLImage = use_egl_image;
	s->outer.ComponentRoleEnum = role_enum;
	gSetCb(inner, &gInnerCb, s);
	pthread_mutex_unlock(&gLock);
	ALOGI("%s: created (%s)", name, e->lib->file);
	*component = &s->outer;
	return OMX_ErrorNone;
}

OMX_ERRORTYPE HeroOMXPlugin::destroyComponentInstance(OMX_COMPONENTTYPE *component)
{
	Shim *s = (Shim *)component;
	OMX_ERRORTYPE r;

	pthread_mutex_lock(&gLock);
	r = gDeinit(s->inner);
	lib_put_locked(s->e->lib);
	pthread_mutex_unlock(&gLock);
	ALOGI("%s: destroyed (0x%x)", s->e->name, r);
	vdw_destroy(s->vw);
	free(s->stash);
	pthread_mutex_destroy(&s->slock);
	free(s);
	return r;
}

OMX_ERRORTYPE HeroOMXPlugin::enumerateComponents(OMX_STRING name, size_t size, OMX_U32 index)
{
	if (index >= kNumComponents)
		return OMX_ErrorNoMore;
	strlcpy(name, kComponents[index].name, size);
	return OMX_ErrorNone;
}

OMX_ERRORTYPE HeroOMXPlugin::getRolesOfComponent(const char *name, Vector<String8> *roles)
{
	const Entry *e = find(name);

	roles->clear();
	if (!e)
		return OMX_ErrorInvalidComponentName;
	roles->push(String8(e->role));
	return OMX_ErrorNone;
}

}  // namespace android

extern "C" android::OMXPluginBase *createOMXPlugin()
{
	android::gInnerCb.EventHandler = android::inner_event;
	android::gInnerCb.EmptyBufferDone = android::inner_ebd;
	android::gInnerCb.FillBufferDone = android::inner_fbd;
	return new android::HeroOMXPlugin;
}

extern "C" void destroyOMXPlugin(android::OMXPluginBase *plugin)
{
	delete plugin;
}
