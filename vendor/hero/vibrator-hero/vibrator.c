/*
 * vibrator.hero: Android 7.1 vibrator HAL for the HTC Hero on the 7.3 LTS kernel (hero-art D88).
 * The stock HAL drives /sys/class/timed_output/vibrator; the LTS kernel has no timed_output: its PMIC vibrator
 * (htc-hero port-lts hero-vibrator.c) is an input device "hero-vibrator" with EV_FF/FF_RUMBLE on ff-memless,
 * which times the effect itself. vibrator_on(ms) uploads one rumble effect of that length and plays it;
 * vibrator_off stops it.
 */
#include <hardware/hardware.h>
#include <hardware/vibrator.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define LOG_TAG "vibrator.hero"
#include <log/log.h>

#define VIB_NAME "hero-vibrator"

static int vib_fd = -1;
static int vib_effect = -1;

static int open_vibrator(void)
{
	DIR *d;
	struct dirent *e;
	char path[64], name[64];

	if (vib_fd >= 0)
		return vib_fd;
	d = opendir("/dev/input");
	if (!d)
		return -errno;
	while ((e = readdir(d))) {
		int fd;

		if (strncmp(e->d_name, "event", 5))
			continue;
		snprintf(path, sizeof(path), "/dev/input/%s", e->d_name);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		memset(name, 0, sizeof(name));
		if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 && !strcmp(name, VIB_NAME)) {
			vib_fd = fd;
			ALOGI("%s is %s", VIB_NAME, path);
			break;
		}
		close(fd);
	}
	closedir(d);
	return vib_fd >= 0 ? vib_fd : -ENODEV;
}

static int play(int value)
{
	struct input_event ev;

	memset(&ev, 0, sizeof(ev));
	ev.type = EV_FF;
	ev.code = vib_effect;
	ev.value = value;
	return write(vib_fd, &ev, sizeof(ev)) == sizeof(ev) ? 0 : -errno;
}

static int vibra_off(vibrator_device_t *dev __unused)
{
	if (vib_fd < 0 || vib_effect < 0)
		return 0;
	play(0);
	return 0;
}

static int vibra_on(vibrator_device_t *dev __unused, unsigned int timeout_ms)
{
	struct ff_effect fx;
	int ret = open_vibrator();

	if (ret < 0)
		return ret;
	if (timeout_ms > 15000)
		timeout_ms = 15000;	/* the driver's cap */
	memset(&fx, 0, sizeof(fx));
	fx.type = FF_RUMBLE;
	fx.id = vib_effect;		/* -1: new effect; else replace the one we have */
	fx.u.rumble.strong_magnitude = 0xffff;
	fx.replay.length = timeout_ms;
	if (ioctl(vib_fd, EVIOCSFF, &fx) < 0) {
		ret = -errno;
		ALOGE("EVIOCSFF: %s", strerror(errno));
		return ret;
	}
	vib_effect = fx.id;
	return play(1);
}

static int vibra_close(hw_device_t *device)
{
	if (vib_fd >= 0) {
		if (vib_effect >= 0)
			ioctl(vib_fd, EVIOCRMFF, vib_effect);
		close(vib_fd);
	}
	vib_fd = -1;
	vib_effect = -1;
	free(device);
	return 0;
}

static int vibra_open(const hw_module_t *module, const char *id __unused, hw_device_t **device)
{
	vibrator_device_t *dev;

	if (open_vibrator() < 0) {
		ALOGE("no %s input device", VIB_NAME);
		return -ENODEV;
	}
	dev = calloc(1, sizeof(*dev));
	if (!dev)
		return -ENOMEM;
	dev->common.tag = HARDWARE_DEVICE_TAG;
	dev->common.module = (hw_module_t *)module;
	dev->common.version = HARDWARE_DEVICE_API_VERSION(1, 0);
	dev->common.close = vibra_close;
	dev->vibrator_on = vibra_on;
	dev->vibrator_off = vibra_off;
	*device = &dev->common;
	return 0;
}

static struct hw_module_methods_t vibrator_module_methods = {
	.open = vibra_open,
};

struct hw_module_t HAL_MODULE_INFO_SYM = {
	.tag = HARDWARE_MODULE_TAG,
	.module_api_version = VIBRATOR_API_VERSION,
	.hal_api_version = HARDWARE_HAL_API_VERSION,
	.id = VIBRATOR_HARDWARE_MODULE_ID,
	.name = "HTC Hero vibrator (input FF)",
	.author = "hero-art",
	.methods = &vibrator_module_methods,
};
