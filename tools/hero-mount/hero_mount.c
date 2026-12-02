// hero-mount: run by init at "on fs" (init.hero.rc), before mount_all /fstab.hero. Replaces the ramdisk's
// hero-mount.sh + loopdio + static busybox (RELEASE.md, K3: the ramdisk must fit the 2.5 MB boot partition with the
// kernel; this is a few KB, built with the kernel's header-only nolibc by build.sh).
//
//   1. waits up to 20 s for the SD card (/dev/block/mmcblk0p1) and mounts its vfat partition on /hero-sd
//   2. attaches <dir>/system.img to /dev/block/loop0 (read-only; read-write with hero.devsys=1, D93) and
//      <dir>/userdata.img to /dev/block/loop1, with direct I/O (stage 6: no double caching through vfat;
//      hero.loopdio=0 leaves it off). <dir> = /hero-sd/<hero.dir= on the command line, default hero-s5>.
//   3. the random seed (release images, RELEASE.md): <dir>/random-seed (512 B, made by the installer) is credited to the
//      kernel's pool (RNDADDENTROPY), then replaced at once with fresh bytes, so a seed is never used twice. Release
//      boot images carry no DTB rng-seed (it would be the same for every user); without the file nothing happens.
//   fstab.hero then mounts loop0 on /system and loop1 on /data. Every step is logged to /dev/kmsg
//   ("hero-mount: ..."), as the script did.
#include <linux/loop.h>
#include <linux/random.h>

static int kmsg = -1;
#define LOG(...) do { char _b[256]; int _n = snprintf(_b, sizeof(_b), "hero-mount: " __VA_ARGS__); \
	if (kmsg >= 0 && _n > 0) write(kmsg, _b, _n < (int)sizeof(_b) ? _n : (int)sizeof(_b) - 1); } while (0)

static char cmdline[1024];

static const char *arg(const char *key, char *val, int len)	// value of key= on the command line, or NULL
{
	int kl = strlen(key);
	for (char *s = cmdline; *s; ) {
		while (*s == ' ' || *s == '\n') s++;
		char *e = s;
		while (*e && *e != ' ' && *e != '\n') e++;
		if (e - s > kl && !strncmp(s, key, kl) && s[kl] == '=') {
			int n = e - s - kl - 1;
			if (n >= len) n = len - 1;
			memcpy(val, s + kl + 1, n);
			val[n] = 0;
			return val;
		}
		s = e;
	}
	return NULL;
}

static int attach(const char *dev, const char *file, int ro, int dio)
{
	for (int try = 0; try < 10; try++, msleep(500)) {
		int ffd = open(file, (ro ? O_RDONLY : O_RDWR) | O_CLOEXEC);
		if (ffd < 0) { LOG("%s try %d: open %s failed (%d)\n", dev, try, file, errno); continue; }
		int lfd = open(dev, O_RDWR | O_CLOEXEC);
		if (lfd < 0) { LOG("%s try %d: open failed (%d)\n", dev, try, errno); close(ffd); continue; }
		struct loop_config c;
		memset(&c, 0, sizeof(c));
		c.fd = ffd;
		c.info.lo_flags = (ro ? LO_FLAGS_READ_ONLY : 0) | (dio ? LO_FLAGS_DIRECT_IO : 0);
		strncpy((char *)c.info.lo_file_name, file, LO_NAME_SIZE - 1);
		int r = ioctl(lfd, LOOP_CONFIGURE, &c);
		if (r < 0) { LOG("%s try %d: LOOP_CONFIGURE failed (%d)\n", dev, try, errno); close(lfd); close(ffd); continue; }
		struct loop_info64 li;
		const char *d = "?";
		if (ioctl(lfd, LOOP_GET_STATUS64, &li) == 0) d = (li.lo_flags & LO_FLAGS_DIRECT_IO) ? "on" : "off";
		LOG("%s = %s%s (try %d), direct I/O %s\n", dev, file, ro ? " -r" : "", try, d);
		close(lfd);
		close(ffd);
		return 0;
	}
	return -1;
}

static void seed(const char *dir)
{
	char path[128];
	struct { struct rand_pool_info i; unsigned char b[512]; } p;
	snprintf(path, sizeof(path), "/hero-sd/%s/random-seed", dir);
	int fd = open(path, O_RDWR | O_CLOEXEC), n, r;
	if (fd < 0) return;
	n = read(fd, p.b, sizeof(p.b));
	if (n < 64) { LOG("random-seed: too short (%d)\n", n); close(fd); return; }
	int rfd = open("/dev/urandom", O_WRONLY | O_CLOEXEC);
	p.i.entropy_count = 256;		/* bits credited: conservative for 512 bytes */
	p.i.buf_size = n;
	r = rfd >= 0 ? ioctl(rfd, RNDADDENTROPY, &p) : -1;
	if (rfd >= 0) close(rfd);
	/* replace it now: the next boot must not reuse this one */
	if (getrandom(p.b, sizeof(p.b), GRND_NONBLOCK) == (ssize_t)sizeof(p.b) && lseek(fd, 0, SEEK_SET) == 0 &&
	    write(fd, p.b, sizeof(p.b)) == (ssize_t)sizeof(p.b)) {
		fsync(fd);
		LOG("random-seed: %d bytes credited (%s), file renewed\n", n, r == 0 ? "ok" : "ioctl failed");
	} else LOG("random-seed: credited (%s), renewing the file FAILED\n", r == 0 ? "ok" : "ioctl failed");
	memset(&p, 0, sizeof(p));
	close(fd);
}

int main(void)
{
	char dir[64], v[16], sys[128], data[128];
	struct stat st;
	int i, fd;
	kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	if ((fd = open("/proc/cmdline", O_RDONLY)) >= 0) { int n = read(fd, cmdline, sizeof(cmdline) - 1); if (n > 0) cmdline[n] = 0; close(fd); }
	for (i = 0; i < 200 && stat("/dev/block/mmcblk0p1", &st) < 0; i++) msleep(100);
	mkdir("/hero-sd", 0755);
	if (mount("/dev/block/mmcblk0p1", "/hero-sd", "vfat", MS_NOATIME, "flush") == 0) LOG("SD mounted after %d x 0.1 s\n", i);
	else LOG("SD mount FAILED (%d)\n", errno);
	if (!arg("hero.dir", dir, sizeof(dir))) strcpy(dir, "hero-s5");
	int devsys = arg("hero.devsys", v, sizeof(v)) && !strcmp(v, "1");
	int dio = !(arg("hero.loopdio", v, sizeof(v)) && !strcmp(v, "0"));
	if (devsys) LOG("system.img: dev mode (read-write loop)\n");
	if (!dio) LOG("loop direct I/O: off (hero.loopdio=0)\n");
	seed(dir);
	snprintf(sys, sizeof(sys), "/hero-sd/%s/system.img", dir);
	snprintf(data, sizeof(data), "/hero-sd/%s/userdata.img", dir);
	int r = attach("/dev/block/loop0", sys, !devsys, dio);
	r |= attach("/dev/block/loop1", data, 0, dio);
	return r ? 1 : 0;
}
