/*
 * gps.hero: Android 7.1 GPS HAL for the HTC Hero (hero-art stage 10, D90).
 *
 * The GPS engine is in the modem (AMSS); Linux reaches it over the ONCRPC router as LOC_API 0x3000008c:00010001
 * ("3200" IDL). This HAL is htc-hero's D14 test client (userland/gpsloc/gpsloc.c, which got fixes on this phone)
 * wrapped in the 7.1 GpsInterface, with GB's AOSP librpc + qcom loc_api-rpc built in (fetch-gb.sh):
 *   - the client sends the exact server version (the legacy 7x00A router rejects 0x00010000, D14 t2);
 *   - UTC time is injected when the engine asks (TIME_REQ every 30 s fails the session otherwise, D14 t3): the
 *     framework's NTP time when it gave one (inject_time), else the system clock;
 *   - XTRA (predicted orbits): on PREDICTED_ORBITS_REQ the framework is asked to download (GpsXtraInterface,
 *     servers in /system/etc/gps.conf) and the data goes in 400-byte parts (at most 255);
 *   - no RPC from the RPC callback thread: callbacks only queue work; one HAL thread (created with the
 *     framework's create_thread_cb, so attached to the VM) does the RPC and calls the framework back.
 * Standalone fixes only (no AGPS/SUPL, no network-initiated requests). Privacy: positions go to the framework
 * only; nothing here logs a latitude, longitude, altitude or satellite angle (counts and accuracy at most).
 */
#define LOG_TAG "gps.hero"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <log/log.h>
#include <hardware/gps.h>

#include "loc_api_rpc_glue.h"

#define XTRA_PART 400
#define XTRA_MAX (255 * XTRA_PART)

static const GpsCallbacks *cbs;
static const GpsXtraCallbacks *xtra_cbs;

static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static pthread_t thr;
static int thr_started, quit;
static rpc_loc_client_handle_type h = -1;
static int glue_ok;

/* work for the HAL thread (set under lk) */
static int want_start, want_stop, want_time, want_xtra_download, want_delete;
static unsigned delete_mask;
static int have_loc, have_sv, have_status, status_val, nmea_n;
static GpsLocation loc;
static GpsSvStatus sv;
#define NMEA_Q 8
static struct { GpsUtcTime t; char s[200]; } nmea[NMEA_Q];
static char *xtra_buf;		/* data handed over by inject_xtra_data */
static int xtra_len;

/* settings */
static uint32_t interval_ms = 1000;
static int navigating;
static int64_t ntp_utc_ms, ntp_ref_ms;	/* the framework's time (inject_time), 0 = none */
static int ntp_unc_ms;
static int fixes, sv_reports;

static int64_t elapsed_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_BOOTTIME, &t);
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void kick(void)
{
	pthread_cond_signal(&cv);
}

/* ---- RPC callback thread: copy and queue only ---- */
static void on_position(const rpc_loc_parsed_position_s_type *p)
{
	if (!(p->valid_mask & RPC_LOC_POS_VALID_SESSION_STATUS) || p->session_status != RPC_LOC_SESS_STATUS_SUCCESS ||
	    !(p->valid_mask & RPC_LOC_POS_VALID_LATITUDE) || !(p->valid_mask & RPC_LOC_POS_VALID_LONGITUDE))
		return;
	memset(&loc, 0, sizeof(loc));
	loc.size = sizeof(loc);
	loc.flags = GPS_LOCATION_HAS_LAT_LONG;
	loc.latitude = p->latitude;
	loc.longitude = p->longitude;
	if (p->valid_mask & RPC_LOC_POS_VALID_ALTITUDE_WRT_ELLIPSOID) {
		loc.flags |= GPS_LOCATION_HAS_ALTITUDE;
		loc.altitude = p->altitude_wrt_ellipsoid;
	}
	if (p->valid_mask & RPC_LOC_POS_VALID_SPEED_HORIZONTAL) {
		loc.flags |= GPS_LOCATION_HAS_SPEED;
		loc.speed = p->speed_horizontal;
	}
	if (p->valid_mask & RPC_LOC_POS_VALID_HEADING) {
		loc.flags |= GPS_LOCATION_HAS_BEARING;
		loc.bearing = p->heading;
	}
	if (p->valid_mask & RPC_LOC_POS_VALID_HOR_UNC_CIRCULAR) {
		loc.flags |= GPS_LOCATION_HAS_ACCURACY;
		loc.accuracy = p->hor_unc_circular;
	}
	loc.timestamp = (p->valid_mask & RPC_LOC_POS_VALID_TIMESTAMP_UTC) && p->timestamp_utc ?
			(GpsUtcTime)p->timestamp_utc : (GpsUtcTime)time(NULL) * 1000;
	have_loc = 1;
	fixes++;
}

static void on_sv(const rpc_loc_gnss_info_s_type *g)
{
	int n = 0, i;

	memset(&sv, 0, sizeof(sv));
	sv.size = sizeof(sv);
	if (g->valid_mask & RPC_LOC_GNSS_INFO_VALID_SV_LIST)
		n = g->sv_list.sv_list_len;
	for (i = 0; i < n && sv.num_svs < GPS_MAX_SVS; i++) {
		const rpc_loc_sv_info_s_type *s = &g->sv_list.sv_list_val[i];
		GpsSvInfo *o = &sv.sv_list[sv.num_svs];

		if (s->system != RPC_LOC_SV_SYSTEM_GPS || s->prn < 1 || s->prn > 32)
			continue;
		o->size = sizeof(*o);
		o->prn = s->prn;
		o->snr = (s->valid_mask & RPC_LOC_SV_INFO_VALID_SNR) ? s->snr : 0;
		o->elevation = (s->valid_mask & RPC_LOC_SV_INFO_VALID_ELEVATION) ? s->elevation : -1;
		o->azimuth = (s->valid_mask & RPC_LOC_SV_INFO_VALID_AZIMUTH) ? s->azimuth : -1;
		if ((s->valid_mask & RPC_LOC_SV_INFO_VALID_HAS_EPH) && s->has_eph)
			sv.ephemeris_mask |= 1u << (s->prn - 1);
		if ((s->valid_mask & RPC_LOC_SV_INFO_VALID_HAS_ALM) && s->has_alm)
			sv.almanac_mask |= 1u << (s->prn - 1);
		if ((s->valid_mask & RPC_LOC_SV_INFO_VALID_PROCESS_STATUS) && s->process_status == RPC_LOC_SV_STATUS_TRACK)
			sv.used_in_fix_mask |= 1u << (s->prn - 1);
		sv.num_svs++;
	}
	have_sv = 1;
	sv_reports++;
}

static void on_nmea(const rpc_loc_nmea_report_s_type *r)
{
	const char *s = r->nmea_sentences.nmea_sentences_val;
	unsigned len = r->nmea_sentences.nmea_sentences_len, i = 0;

	/* one report may hold several sentences separated by CR/LF */
	while (s && i < len && nmea_n < NMEA_Q) {
		unsigned j = i;

		while (j < len && s[j] && s[j] != '\r' && s[j] != '\n')
			j++;
		if (j > i && s[i] == '$') {
			unsigned l = j - i < sizeof(nmea[0].s) - 1 ? j - i : sizeof(nmea[0].s) - 1;

			memcpy(nmea[nmea_n].s, s + i, l);
			nmea[nmea_n].s[l] = 0;
			nmea[nmea_n].t = (GpsUtcTime)time(NULL) * 1000;
			nmea_n++;
		}
		while (j < len && (s[j] == '\r' || s[j] == '\n'))
			j++;
		if (j == i)
			break;
		i = j;
	}
}

static int32 rpc_cb(rpc_loc_client_handle_type ch, rpc_loc_event_mask_type ev, const rpc_loc_event_payload_u_type *pl)
{
	(void)ch;
	pthread_mutex_lock(&lk);
	if (ev & RPC_LOC_EVENT_STATUS_REPORT) {
		const rpc_loc_status_event_s_type *st = &pl->rpc_loc_event_payload_u_type_u.status_report;

		if (st->event == RPC_LOC_STATUS_EVENT_ENGINE_STATE) {
			status_val = st->payload.rpc_loc_status_event_payload_u_type_u.engine_state == RPC_LOC_ENGINE_STATE_ON ?
				     GPS_STATUS_ENGINE_ON : GPS_STATUS_ENGINE_OFF;
			have_status = 1;
		}
	}
	if (ev & RPC_LOC_EVENT_SATELLITE_REPORT)
		on_sv(&pl->rpc_loc_event_payload_u_type_u.gnss_report);
	if (ev & RPC_LOC_EVENT_PARSED_POSITION_REPORT)
		on_position(&pl->rpc_loc_event_payload_u_type_u.parsed_location_report);
	if (ev & RPC_LOC_EVENT_NMEA_POSITION_REPORT)
		on_nmea(&pl->rpc_loc_event_payload_u_type_u.nmea_report);
	if (ev & RPC_LOC_EVENT_ASSISTANCE_DATA_REQUEST) {
		int e = (int)pl->rpc_loc_event_payload_u_type_u.assist_data_request.event;

		if (e == RPC_LOC_ASSIST_DATA_TIME_REQ)
			want_time = 1;
		else if (e == RPC_LOC_ASSIST_DATA_PREDICTED_ORBITS_REQ)
			want_xtra_download = 1;
	}
	kick();
	pthread_mutex_unlock(&lk);
	return RPC_LOC_API_SUCCESS;
}

/* ---- HAL thread: RPC and framework callbacks ---- */
static void rpc_inject_time(void)
{
	rpc_loc_ioctl_data_u_type d;
	int64_t utc;
	int unc;

	if (ntp_utc_ms) {
		utc = ntp_utc_ms + (elapsed_ms() - ntp_ref_ms);
		unc = ntp_unc_ms > 0 ? ntp_unc_ms : 1000;
	} else {
		struct timespec t;

		clock_gettime(CLOCK_REALTIME, &t);
		utc = (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
		unc = 5000;	/* the clock comes from the modem RTC at boot (D14: 5 s worked) */
	}
	memset(&d, 0, sizeof(d));
	d.disc = RPC_LOC_IOCTL_INJECT_UTC_TIME;
	d.rpc_loc_ioctl_data_u_type_u.assistance_data_time.time_utc = (rpc_uint64)utc;
	d.rpc_loc_ioctl_data_u_type_u.assistance_data_time.uncertainty = unc;
	ALOGI("inject UTC time (%s, unc %d ms) -> %d", ntp_utc_ms ? "NTP" : "system clock", unc,
	      (int)loc_ioctl(h, RPC_LOC_IOCTL_INJECT_UTC_TIME, &d));
}

static void rpc_inject_xtra(const char *buf, int len)
{
	rpc_loc_ioctl_data_u_type d;
	rpc_loc_predicted_orbits_data_s_type *o = &d.rpc_loc_ioctl_data_u_type_u.predicted_orbits_data;
	int parts = (len + XTRA_PART - 1) / XTRA_PART, part, off = 0, rc = RPC_LOC_API_SUCCESS;

	if (len <= 0 || len > XTRA_MAX) {
		ALOGW("XTRA: %d bytes (1..%d allowed), not injected", len, XTRA_MAX);
		return;
	}
	memset(&d, 0, sizeof(d));
	d.disc = RPC_LOC_IOCTL_INJECT_PREDICTED_ORBITS_DATA;
	o->format_type = RPC_LOC_PREDICTED_ORBITS_XTRA;
	o->total_size = len;
	o->total_parts = parts;
	for (part = 1; part <= parts; part++) {
		o->part = part;
		o->part_len = len - off < XTRA_PART ? len - off : XTRA_PART;
		o->data_ptr.data_ptr_len = o->part_len;
		o->data_ptr.data_ptr_val = (char *)buf + off;
		rc = loc_ioctl(h, RPC_LOC_IOCTL_INJECT_PREDICTED_ORBITS_DATA, &d);
		if (rc != RPC_LOC_API_SUCCESS)
			break;
		off += o->part_len;
	}
	ALOGI("XTRA inject: %d bytes, %d parts -> %d", len, parts, (int)rc);
}

static void rpc_fix_criteria(void)
{
	rpc_loc_ioctl_data_u_type d;
	rpc_loc_fix_criteria_s_type *fc = &d.rpc_loc_ioctl_data_u_type_u.fix_criteria;

	memset(&d, 0, sizeof(d));
	d.disc = RPC_LOC_IOCTL_SET_FIX_CRITERIA;
	fc->valid_mask = RPC_LOC_FIX_CRIT_VALID_PREFERRED_OPERATION_MODE | RPC_LOC_FIX_CRIT_VALID_RECURRENCE_TYPE |
			 RPC_LOC_FIX_CRIT_VALID_MIN_INTERVAL;
	fc->preferred_operation_mode = RPC_LOC_OPER_MODE_STANDALONE;
	fc->recurrence_type = RPC_LOC_PERIODIC_FIX;
	fc->min_interval = interval_ms < 1000 ? 1000 : interval_ms;
	ALOGI("fix criteria: standalone, every %u ms -> %d", (unsigned)fc->min_interval,
	      (int)loc_ioctl(h, RPC_LOC_IOCTL_SET_FIX_CRITERIA, &d));
}

static void rpc_delete(unsigned mask)
{
	rpc_loc_ioctl_data_u_type d;

	memset(&d, 0, sizeof(d));
	d.disc = RPC_LOC_IOCTL_DELETE_ASSIST_DATA;
	/* the framework only ever asks for all (GPS_DELETE_ALL) in practice; anything else maps to all too */
	d.rpc_loc_ioctl_data_u_type_u.assist_data_delete.type = RPC_LOC_ASSIST_DATA_ALL;
	ALOGI("delete aiding data (framework mask 0x%x) -> %d", mask, (int)loc_ioctl(h, RPC_LOC_IOCTL_DELETE_ASSIST_DATA, &d));
}

static int rpc_open(void)
{
	if (h >= 0)
		return 0;
	if (!glue_ok) {
		extern CLIENT *loc_api_clnt;

		if (!loc_api_glue_init()) {
			ALOGE("loc_api_glue_init failed (no /dev/oncrpc/%08x:%08x?)", LOC_APIPROG, LOC_APIVERS);
			return -1;
		}
		/* D14 t2: send the exact server version (struct CLIENT starts with its xdr pointer, librpc clnt.c) */
		(*(xdr_s_type **)loc_api_clnt)->x_vers = LOC_APIVERS;
		glue_ok = 1;
	}
	h = loc_open(RPC_LOC_EVENT_PARSED_POSITION_REPORT | RPC_LOC_EVENT_SATELLITE_REPORT | RPC_LOC_EVENT_STATUS_REPORT |
		     RPC_LOC_EVENT_NMEA_POSITION_REPORT | RPC_LOC_EVENT_IOCTL_REPORT | RPC_LOC_EVENT_ASSISTANCE_DATA_REQUEST,
		     rpc_cb);
	ALOGI("loc_open -> %d", (int)h);
	return h >= 0 ? 0 : -1;
}

static void hal_thread(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&lk);
	while (!quit) {
		int start = want_start, stop = want_stop, tim = want_time, dl = want_xtra_download, del = want_delete;
		int st = have_status ? status_val : -1, n = nmea_n, i;
		int send_loc = have_loc, send_sv = have_sv;
		GpsLocation l = loc;
		GpsSvStatus s = sv;
		char *xb = xtra_buf;
		int xl = xtra_len;
		typeof(nmea) q;

		if (!(start || stop || tim || dl || del || st >= 0 || n || send_loc || send_sv || xb)) {
			pthread_cond_wait(&cv, &lk);
			continue;
		}
		memcpy(q, nmea, sizeof(q));
		want_start = want_stop = want_time = want_xtra_download = want_delete = 0;
		have_status = have_loc = have_sv = 0;
		nmea_n = 0;
		xtra_buf = NULL;
		pthread_mutex_unlock(&lk);

		/* RPC (never from the RPC callback thread) */
		if (h >= 0) {
			if (del)
				rpc_delete(delete_mask);
			if (xb)
				rpc_inject_xtra(xb, xl);
			if (start) {
				rpc_fix_criteria();
				rpc_inject_time();
				ALOGI("loc_start_fix -> %d", (int)loc_start_fix(h));
			}
			if (tim && !start)
				rpc_inject_time();
			if (stop)
				ALOGI("loc_stop_fix -> %d (%d fixes, %d SV reports so far)", (int)loc_stop_fix(h), fixes,
				      sv_reports);
		}
		free(xb);
		/* framework callbacks */
		if (start && cbs->status_cb) {
			GpsStatus gs = { sizeof(GpsStatus), GPS_STATUS_SESSION_BEGIN };
			cbs->status_cb(&gs);
		}
		if (st >= 0 && cbs->status_cb) {
			GpsStatus gs = { sizeof(GpsStatus), (GpsStatusValue)st };
			cbs->status_cb(&gs);
		}
		if (send_sv && cbs->sv_status_cb)
			cbs->sv_status_cb(&s);
		if (send_loc && navigating && cbs->location_cb)
			cbs->location_cb(&l);
		for (i = 0; i < n && cbs->nmea_cb; i++)
			cbs->nmea_cb(q[i].t, q[i].s, strlen(q[i].s));
		if (stop && cbs->status_cb) {
			GpsStatus gs = { sizeof(GpsStatus), GPS_STATUS_SESSION_END };
			cbs->status_cb(&gs);
		}
		if (dl) {
			if (xtra_cbs && xtra_cbs->download_request_cb) {
				ALOGI("engine asked for XTRA: download requested from the framework");
				xtra_cbs->download_request_cb();
			} else
				ALOGI("engine asked for XTRA: no XTRA callbacks registered");
		}
		pthread_mutex_lock(&lk);
	}
	pthread_mutex_unlock(&lk);
}

/* ---- GpsInterface ---- */
static int hero_init(GpsCallbacks *callbacks)
{
	cbs = callbacks;
	if (rpc_open())
		return -1;
	if (cbs->set_capabilities_cb)
		cbs->set_capabilities_cb(GPS_CAPABILITY_SCHEDULING);
	if (!thr_started) {
		quit = 0;
		thr = cbs->create_thread_cb("gps.hero", hal_thread, NULL);
		thr_started = thr != 0;
	}
	return thr_started ? 0 : -1;
}

static int hero_start(void)
{
	pthread_mutex_lock(&lk);
	navigating = 1;
	want_start = 1;
	kick();
	pthread_mutex_unlock(&lk);
	return 0;
}

static int hero_stop(void)
{
	pthread_mutex_lock(&lk);
	navigating = 0;
	want_stop = 1;
	kick();
	pthread_mutex_unlock(&lk);
	return 0;
}

static void hero_cleanup(void)
{
	pthread_mutex_lock(&lk);
	quit = 1;
	kick();
	pthread_mutex_unlock(&lk);
	/* the framework does not join its threads; the RPC client stays open for the next init */
}

static int hero_inject_time(GpsUtcTime t, int64_t ref, int unc)
{
	pthread_mutex_lock(&lk);
	ntp_utc_ms = t;
	ntp_ref_ms = ref;	/* SystemClock.elapsedRealtime() when t was measured */
	ntp_unc_ms = unc;
	want_time = 1;
	kick();
	pthread_mutex_unlock(&lk);
	return 0;
}

static int hero_inject_location(double lat, double lon, float acc)
{
	(void)lat;
	(void)lon;
	(void)acc;
	return 0;	/* standalone engine: no position seeding (and nothing to log) */
}

static void hero_delete_aiding_data(GpsAidingData flags)
{
	pthread_mutex_lock(&lk);
	delete_mask = flags;
	want_delete = 1;
	kick();
	pthread_mutex_unlock(&lk);
}

static int hero_set_position_mode(GpsPositionMode mode, GpsPositionRecurrence rec, uint32_t min_interval,
				  uint32_t pref_acc, uint32_t pref_time)
{
	(void)mode;	/* MS-based/assisted need a SUPL server: always standalone */
	(void)rec;
	(void)pref_acc;
	(void)pref_time;
	interval_ms = min_interval ? min_interval : 1000;
	return 0;
}

/* ---- XTRA ---- */
static int xtra_init(GpsXtraCallbacks *callbacks)
{
	xtra_cbs = callbacks;
	return 0;
}

static int xtra_inject(char *data, int length)
{
	char *b;

	if (length <= 0 || length > XTRA_MAX)
		return -EINVAL;
	b = malloc(length);
	if (!b)
		return -ENOMEM;
	memcpy(b, data, length);
	pthread_mutex_lock(&lk);
	free(xtra_buf);
	xtra_buf = b;
	xtra_len = length;
	kick();
	pthread_mutex_unlock(&lk);
	return 0;
}

static const GpsXtraInterface xtra_iface = {
	.size = sizeof(GpsXtraInterface),
	.init = xtra_init,
	.inject_xtra_data = xtra_inject,
};

static const void *hero_get_extension(const char *name)
{
	if (!strcmp(name, GPS_XTRA_INTERFACE))
		return &xtra_iface;
	return NULL;
}

static const GpsInterface hero_iface = {
	.size = sizeof(GpsInterface),
	.init = hero_init,
	.start = hero_start,
	.stop = hero_stop,
	.cleanup = hero_cleanup,
	.inject_time = hero_inject_time,
	.inject_location = hero_inject_location,
	.delete_aiding_data = hero_delete_aiding_data,
	.set_position_mode = hero_set_position_mode,
	.get_extension = hero_get_extension,
};

static const GpsInterface *get_iface(struct gps_device_t *dev)
{
	(void)dev;
	return &hero_iface;
}

static int open_gps(const struct hw_module_t *module, const char *id, struct hw_device_t **device)
{
	struct gps_device_t *dev = calloc(1, sizeof(*dev));

	(void)id;
	if (!dev)
		return -ENOMEM;
	dev->common.tag = HARDWARE_DEVICE_TAG;
	dev->common.version = 0;
	dev->common.module = (struct hw_module_t *)module;
	dev->get_gps_interface = get_iface;
	*device = (struct hw_device_t *)dev;
	return 0;
}

static struct hw_module_methods_t gps_methods = { .open = open_gps };

struct hw_module_t HAL_MODULE_INFO_SYM = {
	.tag = HARDWARE_MODULE_TAG,
	.module_api_version = 1,
	.hal_api_version = 0,
	.id = GPS_HARDWARE_MODULE_ID,
	.name = "HTC Hero GPS (AMSS LOC_API over ONCRPC)",
	.author = "hero-art (from htc-hero gpsloc)",
	.methods = &gps_methods,
};
