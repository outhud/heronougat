/*
 * lights.hero (hero-art stage 13, D94): Android 7.1 lights HAL for the HTC Hero on the 7.3 kernel.
 *   backlight      -> /sys/class/backlight/lcd-backlight/brightness (hero_mddi: the panel's CABC PWM, 0-255)
 *   buttons        -> /sys/class/leds/button-backlight (microP GPO: on/off) and jogball-backlight (PWM 0-7)
 *   notifications  -> /sys/class/leds/green, amber (microP): steady colour, no blinking yet (the timer trigger's
 *   battery           delay files appear only once the trigger is set, owned by root); a notification wins over the
 *                     battery state
 * init.hero.rc hands these files to the system user.
 */
#define LOG_TAG "lights.hero"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <log/log.h>
#include <hardware/lights.h>

#define BACKLIGHT	"/sys/class/backlight/lcd-backlight/brightness"
#define BUTTONS		"/sys/class/leds/button-backlight/brightness"
#define JOGBALL		"/sys/class/leds/jogball-backlight/brightness"
#define GREEN		"/sys/class/leds/green/brightness"
#define AMBER		"/sys/class/leds/amber/brightness"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct light_state_t g_notification, g_battery;

static int write_int(const char *path, int v)
{
	char b[16];
	int fd = open(path, O_WRONLY | O_CLOEXEC), n, rc = 0;

	if (fd < 0) {
		static int warned;
		if (!warned++)
			ALOGE("open %s: %s", path, strerror(errno));
		return -errno;
	}
	n = snprintf(b, sizeof b, "%d\n", v);
	if (write(fd, b, n) != n)
		rc = -errno;
	close(fd);
	return rc;
}

static int lum(const struct light_state_t *s)
{
	int c = s->color & 0xffffff;
	return (77 * ((c >> 16) & 0xff) + 150 * ((c >> 8) & 0xff) + 29 * (c & 0xff)) >> 8;
}

static int set_backlight(struct light_device_t *d, const struct light_state_t *s)
{
	int b = lum(s);

	pthread_mutex_lock(&g_lock);
	int rc = write_int(BACKLIGHT, b);
	pthread_mutex_unlock(&g_lock);
	return rc;
}

static int set_buttons(struct light_device_t *d, const struct light_state_t *s)
{
	int on = lum(s) > 0;

	pthread_mutex_lock(&g_lock);
	write_int(BUTTONS, on ? 255 : 0);
	int rc = write_int(JOGBALL, on ? 7 : 0);
	pthread_mutex_unlock(&g_lock);
	return rc;
}

/* lock held: green for a green-ish colour, amber for anything else that is lit, both off for black */
static void update_led(void)
{
	const struct light_state_t *s = (g_notification.color & 0xffffff) ? &g_notification : &g_battery;
	int c = s->color & 0xffffff, r = (c >> 16) & 0xff, g = (c >> 8) & 0xff, b = c & 0xff;
	int green = c && g > r && g >= b, amber = c && !green;

	write_int(GREEN, green ? 255 : 0);
	write_int(AMBER, amber ? 255 : 0);
}

static int set_notifications(struct light_device_t *d, const struct light_state_t *s)
{
	pthread_mutex_lock(&g_lock);
	g_notification = *s;
	update_led();
	pthread_mutex_unlock(&g_lock);
	return 0;
}

static int set_battery(struct light_device_t *d, const struct light_state_t *s)
{
	pthread_mutex_lock(&g_lock);
	g_battery = *s;
	update_led();
	pthread_mutex_unlock(&g_lock);
	return 0;
}

static int close_lights(struct hw_device_t *d)
{
	free(d);
	return 0;
}

static int open_lights(const struct hw_module_t *m, const char *name, struct hw_device_t **out)
{
	int (*set)(struct light_device_t *, const struct light_state_t *);

	if (!strcmp(name, LIGHT_ID_BACKLIGHT))
		set = set_backlight;
	else if (!strcmp(name, LIGHT_ID_BUTTONS))
		set = set_buttons;
	else if (!strcmp(name, LIGHT_ID_NOTIFICATIONS))
		set = set_notifications;
	else if (!strcmp(name, LIGHT_ID_BATTERY))
		set = set_battery;
	else
		return -EINVAL;

	struct light_device_t *d = calloc(1, sizeof *d);
	if (!d)
		return -ENOMEM;
	d->common.tag = HARDWARE_DEVICE_TAG;
	d->common.version = 0;
	d->common.module = (struct hw_module_t *)m;
	d->common.close = close_lights;
	d->set_light = set;
	*out = &d->common;
	return 0;
}

static struct hw_module_methods_t lights_methods = { .open = open_lights };

struct hw_module_t HAL_MODULE_INFO_SYM = {
	.tag = HARDWARE_MODULE_TAG,
	.version_major = 1,
	.version_minor = 0,
	.id = LIGHTS_HARDWARE_MODULE_ID,
	.name = "HTC Hero lights (lcd-backlight, microP LEDs)",
	.author = "hero-art",
	.methods = &lights_methods,
};
