/* Hero sensors HAL for Android 7.1 (hero-art stage 10, D90): sensors.hero, API 1.3.
 * Ported from htc-hero's Gingerbread HAL (gb/device/htc/hero/libsensors, M13 13c): batch/flush (flush
 * answered with a META_DATA_FLUSH_COMPLETE event), the 1.3 sensor_t fields, handles 1..4 (index + 1),
 * timestamps on CLOCK_BOOTTIME (7.1's SensorService base; the accelerometer's input fd is switched to it
 * with EVIOCSCLOCKID). Policy file unchanged from the GB HAL.
 *
 * (GB header:)
 * Kernel interfaces (3.4 port-3.4/m13; standard, so the same on 6.x):
 *   accelerometer  input device "bma150" (input-polldev; rate via its sysfs "poll" attribute)
 *   magnetic field IIO device "ak8973": in_magn_{x,y,z}_raw + in_magn_*_calibbias (offset DAC)
 *   light          IIO device "hero-microp-als": level (0..9), enable
 * Orientation is computed here (no akmd). All conversions / ranging / calibration / orientation are
 * in hero_sensors_policy.c (plain C). Properties: persist.hero.magn.map ("-y,+x,+z" form) overrides
 * the compass axis map; the hard-iron calibration is kept in /data/system/hero-magn.cal.
 *
 * One poll() loop: accel frames arrive on the input fd; magnetic, orientation and light are sampled
 * by the loop at their delays. A pipe wakes poll() on activate/setDelay.
 */
#define LOG_TAG "HeroSensors"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <cutils/log.h>
#include <cutils/properties.h>
#include <hardware/sensors.h>

#include "hero_sensors_policy.h"

#ifndef LOGI
#define LOGI ALOGI
#define LOGW ALOGW
#define LOGE ALOGE
#endif
#define HANDLE(i) ((i) + 1)		/* 7.1: keep sensor handle 0 unused */

enum { H_ACCEL, H_MAGN, H_ORIENT, H_LIGHT, H_NUM };

static const struct sensor_t hero_sensor_list[H_NUM] = {
	{ .name = "BMA150 3-axis Accelerometer", .vendor = "Bosch", .version = 1, .handle = HANDLE(H_ACCEL),
	  .type = SENSOR_TYPE_ACCELEROMETER, .maxRange = 2.0f * HERO_GRAVITY, .resolution = HERO_GRAVITY / 256.0f,
	  .power = 0.2f, .minDelay = 10000, .stringType = SENSOR_STRING_TYPE_ACCELEROMETER, .maxDelay = 200000,
	  .flags = SENSOR_FLAG_CONTINUOUS_MODE },
	{ .name = "AK8973 3-axis Magnetic field sensor", .vendor = "Asahi Kasei", .version = 1, .handle = HANDLE(H_MAGN),
	  .type = SENSOR_TYPE_MAGNETIC_FIELD, .maxRange = 2000.0f, .resolution = 0.3f, .power = 6.8f, .minDelay = 40000,
	  .stringType = SENSOR_STRING_TYPE_MAGNETIC_FIELD, .maxDelay = 1000000, .flags = SENSOR_FLAG_CONTINUOUS_MODE },
	{ .name = "Orientation (BMA150 + AK8973)", .vendor = "Hero HAL", .version = 1, .handle = HANDLE(H_ORIENT),
	  .type = SENSOR_TYPE_ORIENTATION, .maxRange = 360.0f, .resolution = 1.0f, .power = 7.0f, .minDelay = 40000,
	  .stringType = SENSOR_STRING_TYPE_ORIENTATION, .maxDelay = 1000000, .flags = SENSOR_FLAG_CONTINUOUS_MODE },
	{ .name = "microP Light sensor", .vendor = "HTC", .version = 1, .handle = HANDLE(H_LIGHT),
	  .type = SENSOR_TYPE_LIGHT, .maxRange = 10240.0f, .resolution = 1.0f, .power = 0.5f, .minDelay = 0,
	  .stringType = SENSOR_STRING_TYPE_LIGHT, .maxDelay = 1000000, .flags = SENSOR_FLAG_ON_CHANGE_MODE },
};

struct hero_sensors {
	struct sensors_poll_device_1 dev;
	int flush_pending;		/* bitmask of indices with a flush to answer */
	pthread_mutex_t lock;
	int enabled;			/* bitmask of handles */
	int64_t delay_ns[H_NUM];
	int64_t next_ns[H_NUM];
	int accel_fd;
	char accel_poll[160];		/* sysfs poll interval of the bma150 input device */
	char magn_dir[96], als_dir[96];
	int wake[2];
	float acc[3];			/* last accel, device axes, m/s^2 */
	int have_acc;
	float mag[3];			/* last field, device axes, uT */
	int have_mag;
	int64_t mag_ns;			/* time of the last compass reading */
	int raw_acc[3];
	int last_level;
	struct hero_axis_map magn_map;
	struct hero_magn_cal cal;
	int cal_dirty;
	int64_t cal_saved_ns;
	int dac_pending;		/* the DAC could not be written yet (sysfs ownership set later at boot) */
};

static int64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_BOOTTIME, &t);
	return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}

static int sysfs_read_int(const char *dir, const char *attr, int *v)
{
	char p[160], b[32];
	int fd, n;

	snprintf(p, sizeof(p), "%s/%s", dir, attr);
	fd = open(p, O_RDONLY);
	if (fd < 0)
		return -errno;
	n = read(fd, b, sizeof(b) - 1);
	close(fd);
	if (n <= 0)
		return -EIO;
	b[n] = 0;
	*v = atoi(b);
	return 0;
}

static int sysfs_write_int(const char *path, int v)
{
	char b[16];
	int fd = open(path, O_WRONLY), n, ret;

	if (fd < 0)
		return -errno;
	n = snprintf(b, sizeof(b), "%d\n", v);
	ret = write(fd, b, n) == n ? 0 : -errno;
	close(fd);
	return ret;
}

static void find_iio(const char *name, char *out, size_t len)
{
	DIR *d = opendir("/sys/bus/iio/devices");
	struct dirent *de;

	out[0] = 0;
	while (d && (de = readdir(d))) {
		char p[128], nm[32] = "";
		FILE *f;
		snprintf(p, sizeof(p), "/sys/bus/iio/devices/%s/name", de->d_name);
		f = fopen(p, "r");
		if (!f)
			continue;
		if (fgets(nm, sizeof(nm), f) && !strncmp(nm, name, strlen(name)) && nm[strlen(name)] == '\n')
			snprintf(out, len, "/sys/bus/iio/devices/%s", de->d_name);
		fclose(f);
	}
	if (d)
		closedir(d);
}

static int open_input(const char *want, char *sysfs_poll, size_t len)
{
	int i;

	for (i = 0; i < 32; i++) {
		char p[64], nm[64] = "";
		int fd;
		snprintf(p, sizeof(p), "/dev/input/event%d", i);
		fd = open(p, O_RDONLY | O_NONBLOCK);
		if (fd < 0)
			continue;
		if (ioctl(fd, EVIOCGNAME(sizeof(nm)), nm) > 0 && !strcmp(nm, want)) {
			snprintf(sysfs_poll, len, "/sys/class/input/event%d/device/poll", i);
			return fd;
		}
		close(fd);
	}
	return -1;
}

/* ---- calibration file ---- */
#define CAL_FILE "/data/system/hero-magn.cal"

static void cal_load(struct hero_sensors *s)
{
	char b[256];
	int fd = open(CAL_FILE, O_RDONLY), n;

	hero_magn_cal_init(&s->cal);
	if (fd < 0)
		return;
	n = read(fd, b, sizeof(b) - 1);
	close(fd);
	if (n > 0) {
		b[n] = 0;
		if (hero_magn_cal_parse(&s->cal, b))
			hero_magn_cal_init(&s->cal);
		else
			LOGI("compass calibration loaded: %s", b);
	}
}

static void cal_save(struct hero_sensors *s)
{
	char b[256];
	int n = hero_magn_cal_format(&s->cal, b, sizeof(b));
	int fd = open(CAL_FILE ".tmp", O_WRONLY | O_CREAT | O_TRUNC, 0600);

	if (fd < 0)
		return;
	if (write(fd, b, n) == n && !fsync(fd)) {
		close(fd);
		rename(CAL_FILE ".tmp", CAL_FILE);
	} else
		close(fd);
	s->cal_dirty = 0;
	s->cal_saved_ns = now_ns();
}

static void magn_apply_dac(struct hero_sensors *s)
{
	char p[160];
	int i;

	s->dac_pending = 0;
	for (i = 0; i < 3; i++) {
		snprintf(p, sizeof(p), "%s/in_magn_%c_calibbias", s->magn_dir, 'x' + i);
		if (sysfs_write_int(p, s->cal.dac[i])) {
			if (!s->dac_pending)
				LOGW("cannot set %s yet: %s (will retry)", p, strerror(errno));
			s->dac_pending = 1;
		}
	}
}

/* returns 1 with s->mag updated, 0 if the reading was a re-range, <0 on error */
static int magn_sample(struct hero_sensors *s)
{
	int raw[3], nd[3], i;
	float chip[3];

	if (!s->magn_dir[0])
		return -ENODEV;
	if (s->dac_pending) {
		magn_apply_dac(s);
		if (s->dac_pending)
			return -EACCES;	/* raw values at an unknown DAC are useless */
	}
	for (i = 0; i < 3; i++) {
		char a[24];
		snprintf(a, sizeof(a), "in_magn_%c_raw", 'x' + i);
		if (sysfs_read_int(s->magn_dir, a, &raw[i]))
			return -EIO;
	}
	if (hero_magn_update(&s->cal, raw, nd, chip)) {
		memcpy(s->cal.dac, nd, sizeof(nd));
		magn_apply_dac(s);
		s->cal_dirty = 1;
		return 0;
	}
	if (s->cal.valid && (s->cal.samples & 255) == 0)
		s->cal_dirty = 1;
	hero_axis_apply(&s->magn_map, chip, s->mag);
	s->have_mag = 1;
	return 1;
}

/* ---- device ops ---- */
static void wake_loop(struct hero_sensors *s)
{
	char c = 1;
	write(s->wake[1], &c, 1);
}

static void update_accel_rate(struct hero_sensors *s)
{
	int64_t d = 200000000LL;
	int ms;

	if (s->enabled & (1 << H_ACCEL))
		d = s->delay_ns[H_ACCEL];
	if ((s->enabled & (1 << H_ORIENT)) && s->delay_ns[H_ORIENT] < d)
		d = s->delay_ns[H_ORIENT];
	ms = (int)(d / 1000000);
	if (ms < 10)
		ms = 10;
	if (ms > 100)
		ms = 100;	/* input-polldev max */
	if (s->accel_poll[0])
		sysfs_write_int(s->accel_poll, ms);
}

static int hero_activate(struct sensors_poll_device_t *dev, int handle, int en)
{
	struct hero_sensors *s = (struct hero_sensors *)dev;
	int need_accel;

	handle -= 1;
	if (handle < 0 || handle >= H_NUM)
		return -EINVAL;
	pthread_mutex_lock(&s->lock);
	if (en)
		s->enabled |= 1 << handle;
	else
		s->enabled &= ~(1 << handle);
	need_accel = s->enabled & ((1 << H_ACCEL) | (1 << H_ORIENT));
	if (need_accel && s->accel_fd < 0) {
		s->accel_fd = open_input("bma150", s->accel_poll, sizeof(s->accel_poll));
		if (s->accel_fd < 0)
			LOGE("no bma150 input device");
		else {
			int clk = CLOCK_BOOTTIME;
			if (ioctl(s->accel_fd, EVIOCSCLOCKID, &clk))
				LOGW("EVIOCSCLOCKID: %s", strerror(errno));
		}
		s->have_acc = 0;
		/* the input core only sends changed values: seed all three axes from the current state
		 * (13c g1: the first frame after open carried z only) */
		if (s->accel_fd >= 0) {
			int k;
			for (k = 0; k < 3; k++) {
				struct input_absinfo ai;
				if (!ioctl(s->accel_fd, EVIOCGABS(ABS_X + k), &ai))
					s->raw_acc[k] = ai.value;
			}
		}
	} else if (!need_accel && s->accel_fd >= 0) {
		close(s->accel_fd);	/* input-polldev stops polling on the last close */
		s->accel_fd = -1;
	}
	update_accel_rate(s);
	if (handle == H_LIGHT && s->als_dir[0]) {
		char p[128];
		snprintf(p, sizeof(p), "%s/enable", s->als_dir);
		sysfs_write_int(p, en ? 1 : 0);
		s->last_level = -1;
	}
	if (en)
		s->next_ns[handle] = 0;
	if (!(s->enabled & ((1 << H_MAGN) | (1 << H_ORIENT))) && s->cal_dirty)
		cal_save(s);
	LOGI("activate %s %d -> enabled 0x%x", hero_sensor_list[handle].name, en, s->enabled);
	pthread_mutex_unlock(&s->lock);
	wake_loop(s);
	return 0;
}

static int hero_set_delay(struct sensors_poll_device_t *dev, int handle, int64_t ns)
{
	struct hero_sensors *s = (struct hero_sensors *)dev;

	handle -= 1;
	if (handle < 0 || handle >= H_NUM)
		return -EINVAL;
	pthread_mutex_lock(&s->lock);
	if (ns < hero_sensor_list[handle].minDelay * 1000LL)
		ns = hero_sensor_list[handle].minDelay * 1000LL;
	s->delay_ns[handle] = ns;
	update_accel_rate(s);
	pthread_mutex_unlock(&s->lock);
	wake_loop(s);
	return 0;
}

static int hero_batch(struct sensors_poll_device_1 *dev, int handle, int flags, int64_t period_ns,
		      int64_t timeout)
{
	(void)flags;
	(void)timeout;	/* no hardware FIFO: events are reported as they come */
	return hero_set_delay((struct sensors_poll_device_t *)dev, handle, period_ns);
}

static int hero_flush(struct sensors_poll_device_1 *dev, int handle)
{
	struct hero_sensors *s = (struct hero_sensors *)dev;
	int i = handle - 1;

	if (i < 0 || i >= H_NUM)
		return -EINVAL;
	pthread_mutex_lock(&s->lock);
	if (!(s->enabled & (1 << i))) {
		pthread_mutex_unlock(&s->lock);
		return -EINVAL;
	}
	s->flush_pending |= 1 << i;
	pthread_mutex_unlock(&s->lock);
	wake_loop(s);
	return 0;
}

static void emit(sensors_event_t *e, int handle, int64_t ts, const float v[3])
{
	memset(e, 0, sizeof(*e));
	e->version = sizeof(*e);
	e->sensor = HANDLE(handle);
	e->type = hero_sensor_list[handle].type;
	e->timestamp = ts;
	if (handle == H_LIGHT) {
		e->light = v[0];
	} else {
		e->data[0] = v[0];
		e->data[1] = v[1];
		e->data[2] = v[2];
		e->acceleration.status = SENSOR_STATUS_ACCURACY_MEDIUM;
	}
}

static int hero_poll(struct sensors_poll_device_t *dev, sensors_event_t *data, int count)
{
	struct hero_sensors *s = (struct hero_sensors *)dev;

	for (;;) {
		struct pollfd pf[2];
		int n = 0, nfds = 1, i, timeout = -1;
		int64_t now = now_ns();

		pthread_mutex_lock(&s->lock);
		/* flush requests: no FIFO, so a flush completes at once */
		for (i = 0; i < H_NUM && n < count; i++)
			if (s->flush_pending & (1 << i)) {
				s->flush_pending &= ~(1 << i);
				memset(&data[n], 0, sizeof(data[n]));
				data[n].version = META_DATA_VERSION;
				data[n].type = SENSOR_TYPE_META_DATA;
				data[n].meta_data.what = META_DATA_FLUSH_COMPLETE;
				data[n].meta_data.sensor = HANDLE(i);
				n++;
			}
		/* timed sensors */
		for (i = H_MAGN; i < H_NUM && n < count; i++) {
			int64_t period = i == H_LIGHT ? 500000000LL : s->delay_ns[i];
			if (!(s->enabled & (1 << i)))
				continue;
			if (now >= s->next_ns[i]) {
				s->next_ns[i] = now + period;
				if (i == H_MAGN || i == H_ORIENT) {
					/* one compass reading serves both within 20 ms */
					if (!s->have_mag || now - s->mag_ns > 15000000LL) {
						magn_sample(s);
						s->mag_ns = now;
					}
					if (!s->have_mag)
						continue;
					if (i == H_MAGN) {
						emit(&data[n++], H_MAGN, now, s->mag);
						if (!s->cal.valid)
							data[n - 1].magnetic.status = SENSOR_STATUS_ACCURACY_LOW;
					} else if (s->have_acc) {
						float o[3];
						if (!hero_orientation(s->acc, s->mag, o)) {
							emit(&data[n++], H_ORIENT, now, o);
							if (!s->cal.valid)
								data[n - 1].orientation.status = SENSOR_STATUS_ACCURACY_LOW;
						}
					}
				} else {
					int level;
					if (s->als_dir[0] && !sysfs_read_int(s->als_dir, "level", &level) &&
					    level != s->last_level) {
						float v[3] = { hero_light_lux(level), 0, 0 };
						s->last_level = level;
						emit(&data[n++], H_LIGHT, now, v);
					}
				}
			}
			if (s->enabled & (1 << i)) {
				int64_t left = (s->next_ns[i] - now) / 1000000;
				if (left < 0)
					left = 0;
				if (timeout < 0 || left < timeout)
					timeout = (int)left;
			}
		}
		if (s->cal_dirty && now - s->cal_saved_ns > 60000000000LL)
			cal_save(s);
		pf[0].fd = s->wake[0];
		pf[0].events = POLLIN;
		if (s->accel_fd >= 0) {
			pf[1].fd = s->accel_fd;
			pf[1].events = POLLIN;
			nfds = 2;
		}
		pthread_mutex_unlock(&s->lock);
		if (n)
			return n;
		if (poll(pf, nfds, timeout) < 0 && errno != EINTR)
			return -errno;
		if (pf[0].revents & POLLIN) {
			char b[16];
			read(s->wake[0], b, sizeof(b));
		}
		if (nfds == 2 && (pf[1].revents & POLLIN)) {
			struct input_event ev[32];
			int got;
			pthread_mutex_lock(&s->lock);
			got = s->accel_fd >= 0 ? read(s->accel_fd, ev, sizeof(ev)) : -1;
			for (i = 0; got > 0 && i < got / (int)sizeof(ev[0]); i++) {
				if (ev[i].type == EV_ABS && ev[i].code <= ABS_Z)
					s->raw_acc[ev[i].code] = ev[i].value;
				else if (ev[i].type == EV_SYN && ev[i].code == SYN_REPORT) {
					hero_accel_convert(s->raw_acc, s->acc);
					s->have_acc = 1;
					if ((s->enabled & (1 << H_ACCEL)) && n < count)
						emit(&data[n++], H_ACCEL,
						     (int64_t)ev[i].time.tv_sec * 1000000000LL + ev[i].time.tv_usec * 1000LL,
						     s->acc);
				}
			}
			pthread_mutex_unlock(&s->lock);
			if (n)
				return n;
		}
	}
}

static int hero_close(struct hw_device_t *dev)
{
	struct hero_sensors *s = (struct hero_sensors *)dev;

	if (s->cal_dirty)
		cal_save(s);
	if (s->accel_fd >= 0)
		close(s->accel_fd);
	close(s->wake[0]);
	close(s->wake[1]);
	free(s);
	return 0;
}

static int hero_open(const struct hw_module_t *module, const char *id, struct hw_device_t **device)
{
	struct hero_sensors *s;
	char map[PROPERTY_VALUE_MAX];
	int i;

	if (strcmp(id, SENSORS_HARDWARE_POLL))
		return -EINVAL;
	s = calloc(1, sizeof(*s));
	if (!s)
		return -ENOMEM;
	s->dev.common.tag = HARDWARE_DEVICE_TAG;
	s->dev.common.version = SENSORS_DEVICE_API_VERSION_1_3;
	s->dev.common.module = (struct hw_module_t *)module;
	s->dev.common.close = hero_close;
	s->dev.activate = hero_activate;
	s->dev.setDelay = hero_set_delay;
	s->dev.poll = hero_poll;
	s->dev.batch = hero_batch;
	s->dev.flush = hero_flush;
	pthread_mutex_init(&s->lock, NULL);
	s->accel_fd = -1;
	s->last_level = -1;
	for (i = 0; i < H_NUM; i++)
		s->delay_ns[i] = 200000000LL;
	if (pipe(s->wake)) {
		free(s);
		return -errno;
	}
	fcntl(s->wake[0], F_SETFL, O_NONBLOCK);
	find_iio("ak8973", s->magn_dir, sizeof(s->magn_dir));
	find_iio("hero-microp-als", s->als_dir, sizeof(s->als_dir));
	s->magn_map = hero_magn_map;
	if (property_get("persist.hero.magn.map", map, "") > 0 && hero_axis_map_parse(map, &s->magn_map))
		LOGE("bad persist.hero.magn.map '%s': using the default", map);
	cal_load(s);
	if (s->magn_dir[0])
		magn_apply_dac(s);
	LOGI("Hero sensors: compass %s, light %s, compass map %c%c,%c%c,%c%c",
	     s->magn_dir[0] ? s->magn_dir : "none", s->als_dir[0] ? s->als_dir : "none",
	     s->magn_map.sign[0] < 0 ? '-' : '+', 'x' + s->magn_map.src[0],
	     s->magn_map.sign[1] < 0 ? '-' : '+', 'x' + s->magn_map.src[1],
	     s->magn_map.sign[2] < 0 ? '-' : '+', 'x' + s->magn_map.src[2]);
	*device = &s->dev.common;
	return 0;
}

static int hero_get_sensors_list(struct sensors_module_t *module, struct sensor_t const **list)
{
	*list = hero_sensor_list;
	return H_NUM;
}

static struct hw_module_methods_t hero_module_methods = { .open = hero_open };

struct sensors_module_t HAL_MODULE_INFO_SYM = {
	.common = {
		.tag = HARDWARE_MODULE_TAG,
		.module_api_version = SENSORS_MODULE_API_VERSION_0_1,
		.hal_api_version = HARDWARE_HAL_API_VERSION,
		.id = SENSORS_HARDWARE_MODULE_ID,
		.name = "Hero sensors (BMA150, AK8973, microP light)",
		.author = "hero-art (from the htc-hero GB HAL)",
		.methods = &hero_module_methods,
	},
	.get_sensors_list = hero_get_sensors_list,
};
