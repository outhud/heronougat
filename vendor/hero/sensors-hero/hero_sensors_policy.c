/* Hero sensor policy (M13 13c), see hero_sensors_policy.h. Plain C99 + libm. */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "hero_sensors_policy.h"

const struct hero_axis_map hero_accel_map = { { 0, 1, 2 }, { -1, 1, -1 } };
const struct hero_axis_map hero_magn_map  = { { 1, 0, 2 }, { -1, 1, 1 } };

int hero_axis_map_parse(const char *s, struct hero_axis_map *m)
{
	struct hero_axis_map t;
	int i, seen = 0;

	for (i = 0; i < 3; i++) {
		int sign = 1;
		while (*s == ' ' || *s == ',')
			s++;
		if (*s == '-' || *s == '+')
			sign = *s++ == '-' ? -1 : 1;
		if (*s < 'x' || *s > 'z')
			return -1;
		t.src[i] = *s++ - 'x';
		t.sign[i] = sign;
		if (seen & (1 << t.src[i]))
			return -1;
		seen |= 1 << t.src[i];
	}
	*m = t;
	return 0;
}

void hero_axis_apply(const struct hero_axis_map *m, const float in[3], float out[3])
{
	float t[3];
	int i;

	for (i = 0; i < 3; i++)
		t[i] = m->sign[i] * in[m->src[i]];
	memcpy(out, t, sizeof(t));
}

void hero_accel_convert(const int raw[3], float out[3])
{
	float in[3] = { raw[0] * HERO_GRAVITY / 256.0f, raw[1] * HERO_GRAVITY / 256.0f,
			raw[2] * HERO_GRAVITY / 256.0f };
	hero_axis_apply(&hero_accel_map, in, out);
}

/* ---- magnetometer ---- */
#define EARTH_UT 48.0f		/* nominal total field used to set the scale from a calibration */
#define DEFAULT_UT_PER_COUNT 0.3f	/* estimate until calibrated (13a: no reference) */
#define MIN_SPAN 40.0f		/* counts of span per axis before the hard-iron offset is trusted */

void hero_magn_cal_init(struct hero_magn_cal *c)
{
	int i;

	memset(c, 0, sizeof(*c));
	for (i = 0; i < 3; i++) {
		c->min[i] = 1e9f;
		c->max[i] = -1e9f;
	}
	c->ut_per_count = DEFAULT_UT_PER_COUNT;
}

int hero_magn_update(struct hero_magn_cal *c, const int raw[3], int new_dac[3], float out_ut[3])
{
	int i, change = 0;

	for (i = 0; i < 3; i++) {
		new_dac[i] = c->dac[i];
		if (raw[i] > HERO_MAGN_RANGE || raw[i] < -HERO_MAGN_RANGE) {
			/* a positive DAC step lowers the output by ~16 counts */
			int d = c->dac[i] + (int)lrintf(raw[i] / HERO_MAGN_DAC_STEP);
			if (d > 127)
				d = 127;
			if (d < -127)
				d = -127;
			if (d != c->dac[i]) {
				new_dac[i] = d;
				change = 1;
			}
		}
	}
	if (change)
		return 1;
	c->samples++;
	for (i = 0; i < 3; i++) {
		float f = raw[i] + HERO_MAGN_DAC_STEP * c->dac[i];	/* de-ranged field, counts */
		if (f < c->min[i])
			c->min[i] = f;
		if (f > c->max[i])
			c->max[i] = f;
		out_ut[i] = f;
	}
	if (c->max[0] - c->min[0] > MIN_SPAN && c->max[1] - c->min[1] > MIN_SPAN &&
	    c->max[2] - c->min[2] > MIN_SPAN) {
		float r = 0;
		for (i = 0; i < 3; i++) {
			c->off[i] = (c->max[i] + c->min[i]) / 2;
			r += (c->max[i] - c->min[i]) / 2;
		}
		c->ut_per_count = EARTH_UT / (r / 3);
		c->valid = 1;
	}
	for (i = 0; i < 3; i++)
		out_ut[i] = (out_ut[i] - c->off[i]) * c->ut_per_count;
	return 0;
}

int hero_magn_cal_format(const struct hero_magn_cal *c, char *buf, int len)
{
	return snprintf(buf, len, "dac %d %d %d off %.2f %.2f %.2f min %.1f %.1f %.1f max %.1f %.1f %.1f scale %.4f valid %d\n",
			c->dac[0], c->dac[1], c->dac[2], c->off[0], c->off[1], c->off[2],
			c->min[0], c->min[1], c->min[2], c->max[0], c->max[1], c->max[2], c->ut_per_count, c->valid);
}

int hero_magn_cal_parse(struct hero_magn_cal *c, const char *buf)
{
	struct hero_magn_cal t;

	hero_magn_cal_init(&t);
	if (sscanf(buf, "dac %d %d %d off %f %f %f min %f %f %f max %f %f %f scale %f valid %d",
		   &t.dac[0], &t.dac[1], &t.dac[2], &t.off[0], &t.off[1], &t.off[2],
		   &t.min[0], &t.min[1], &t.min[2], &t.max[0], &t.max[1], &t.max[2],
		   &t.ut_per_count, &t.valid) != 14)
		return -1;
	if (!(t.ut_per_count > 0.01f && t.ut_per_count < 10.0f))
		return -1;
	*c = t;
	return 0;
}

/* ---- orientation ---- */
#define RAD2DEG (180.0f / (float)M_PI)

int hero_orientation(const float a[3], const float m[3], float out[3])
{
	/* SensorManager.getRotationMatrix(): H = m x a (east), M = a x H (north), A = a (up) */
	float Hx = m[1] * a[2] - m[2] * a[1];
	float Hy = m[2] * a[0] - m[0] * a[2];
	float Hz = m[0] * a[1] - m[1] * a[0];
	float nh = sqrtf(Hx * Hx + Hy * Hy + Hz * Hz);
	float na = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
	float Ax, Ay, Az, My;

	if (nh < 0.1f || na < 0.1f)
		return -1;	/* free fall or field parallel to gravity */
	Hx /= nh; Hy /= nh; Hz /= nh;
	Ax = a[0] / na; Ay = a[1] / na; Az = a[2] / na;
	My = Az * Hx - Ax * Hz;
	/* azimuth = atan2(R[0][1], R[1][1]) = atan2(Hy, My) */
	out[0] = atan2f(Hy, My) * RAD2DEG;
	if (out[0] < 0)
		out[0] += 360.0f;
	/* legacy pitch (-180..180): -90 upright, 0 flat face up, 180 face down */
	out[1] = atan2f(-Ay, Az) * RAD2DEG;
	/* legacy roll (-90..90): -90 when the right edge points up (13-0 stock) */
	out[2] = asinf(-Ax) * RAD2DEG;
	return 0;
}

/* ---- light ---- */
float hero_light_lux(int level)
{
	/* the vendor microP reports level 0..9 only (thresholds 0 0 0 6 24 60 425 497 569 638 on its
	 * ADC); lux per level is an approximation in the spirit of HTC's framework tables */
	static const float lux[10] = { 10, 40, 90, 160, 225, 320, 640, 1280, 2600, 5800 };

	if (level < 0)
		level = 0;
	if (level > 9)
		level = 9;
	return lux[level];
}
