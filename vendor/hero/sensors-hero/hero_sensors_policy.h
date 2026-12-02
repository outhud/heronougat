/* Hero sensor policy (M13 13c): plain C, no Android headers, so it carries to a later Android sensors
 * HAL, iio-sensor-proxy-style Linux userspace or a test program on the host.
 *
 * Inputs are what the 3.4 (and, with the same drivers, 6.x) kernel reports in CHIP axes:
 *   accel  "bma150" input device ABS_X/Y/Z, 256 counts/g (+-2 g)
 *   magn   IIO "ak8973" in_magn_{x,y,z}_raw (8-bit output - 128) with the offset DAC (calibbias)
 *   light  IIO "hero-microp-als" level 0..9 (+ raw ADC)
 * Outputs are Android conventions (m/s^2, uT, degrees, lux; device axes x right, y up, z out of the
 * screen; accel reads +g on the axis pointing up).
 */
#ifndef HERO_SENSORS_POLICY_H
#define HERO_SENSORS_POLICY_H

/* chip -> device axis map: out[i] = sign[i] * in[src[i]] */
struct hero_axis_map { int src[3]; int sign[3]; };

/* 13-0: accel = (-x, +y, -z) (stock akmd + open HTC libsensors, landscape screenshot) */
extern const struct hero_axis_map hero_accel_map;
/* vendor HERO_LAYOUTS[0] + libsensors signs: magn = (-y, +x, +z) (not yet confirmed by rotating the phone) */
extern const struct hero_axis_map hero_magn_map;
/* parse "-y,+x,+z" (property override); returns 0 on success */
int hero_axis_map_parse(const char *s, struct hero_axis_map *m);
void hero_axis_apply(const struct hero_axis_map *m, const float in[3], float out[3]);

#define HERO_GRAVITY 9.80665f
void hero_accel_convert(const int raw[3], float out_ms2[3]);

/* AK8973 ranging + hard-iron calibration */
#define HERO_MAGN_DAC_STEP 16.2f	/* counts per DAC step (13a: 81/5, 49/3, 147/9) */
#define HERO_MAGN_RANGE 100		/* re-range when |raw| > this (the output clips at -128..127) */
struct hero_magn_cal {
	int dac[3];		/* current DAC per chip axis */
	float min[3], max[3];	/* range of the de-ranged field seen (counts) */
	float off[3];		/* hard-iron offset (counts, chip axes) */
	float ut_per_count;	/* scale */
	int valid;		/* off/scale come from a full enough rotation */
	unsigned samples;
};
void hero_magn_cal_init(struct hero_magn_cal *c);
/* One reading. raw = IIO raw at the DAC in c->dac. Returns 1 and fills new_dac if the DAC should
 * change (the reading is then discarded), else 0 and out_ut = calibrated field in CHIP axes, uT. */
int hero_magn_update(struct hero_magn_cal *c, const int raw[3], int new_dac[3], float out_ut[3]);
/* text form for a calibration file: "dac x y z off x y z scale s valid v" */
int hero_magn_cal_format(const struct hero_magn_cal *c, char *buf, int len);
int hero_magn_cal_parse(struct hero_magn_cal *c, const char *buf);

/* legacy Android ORIENTATION (degrees): azimuth 0..360 (magnetic north, about -z), pitch -180..180,
 * roll -90..90 (13-0 stock: phone on its left edge, right edge up -> roll -86.5). Device axes. */
int hero_orientation(const float acc[3], const float mag[3], float out_deg[3]);

/* light level 0..9 (vendor microP table) -> lux (approximate) */
float hero_light_lux(int level);

#endif
