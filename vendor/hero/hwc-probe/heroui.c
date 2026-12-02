// heroui SCRIPT|- : native UI driver for the stage 13h benchmark suite (HWC.md). Injects touches into the
// touchscreen and keys into the key devices by writing input events (no Java VM, no `input`, no `am`: on
// this phone each of those starts a VM that competes with what is measured, D47/D94) and timestamps every
// action with CLOCK_MONOTONIC (the clock of SurfaceFlinger's --latency columns).
// Script lines (screen pixels, portrait 320x480; '#' comments):
//   tap X Y [HOLD_MS]            touch down/up
//   swipe X0 Y0 X1 Y1 MS [STEPS]  a drag (default 15 steps)
//   key NAME|CODE [HOLD_MS]      HOME BACK MENU POWER(KEY_END) or a number; sent to the device that has it
//   wait MS
//   mark LABEL                   prints "mark LABEL <ns>"
// Each action prints "<verb> <label/args> <CLOCK_MONOTONIC ns of its first event>". Devices are found by
// name in /dev/input (touch: synaptics-rmi-touchscreen; keys: any device whose key bitmap has the code).
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static int touch = -1, tminx, tmaxx, tminy, tmaxy, trackid = 100;
static long long now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000LL + t.tv_nsec; }
static void ms(int m) { if (m > 0) usleep(m * 1000); }
static void ev(int fd, int type, int code, int value) {
    struct input_event e; memset(&e, 0, sizeof e); e.type = type; e.code = code; e.value = value;
    if (write(fd, &e, sizeof e) != sizeof e) perror("write");
}
static int findDev(const char* name, int keycode) {
    DIR* d = opendir("/dev/input"); struct dirent* de; char p[64], n[96];
    while (d && (de = readdir(d))) {
        if (strncmp(de->d_name, "event", 5)) continue;
        snprintf(p, sizeof p, "/dev/input/%s", de->d_name);
        int fd = open(p, O_RDWR | O_CLOEXEC); if (fd < 0) continue;
        if (name) { n[0] = 0; ioctl(fd, EVIOCGNAME(sizeof n), n); if (!strcmp(n, name)) { closedir(d); return fd; } }
        else { unsigned char bits[KEY_MAX / 8 + 1]; memset(bits, 0, sizeof bits); ioctl(fd, EVIOCGBIT(EV_KEY, sizeof bits), bits);
               if (bits[keycode / 8] & (1 << (keycode % 8))) { closedir(d); return fd; } }
        close(fd);
    }
    if (d) closedir(d);
    return -1;
}
static int rx(int x) { return tminx + (long)x * (tmaxx - tminx) / 319; }
static int ry(int y) { return tminy + (long)y * (tmaxy - tminy) / 479; }
// The input core drops a value equal to the one it holds (per slot for ABS_MT_*, per key), but Android's
// InputReader forgets its copy whenever it resets the device (a framework restart): a tap at the same place
// as the previous one then arrived without its X (s13h-k8: hover events at x = -3.8). Every value is sent
// twice, first off by one, so the core always passes the final one.
static void abs2(int code, int v) { ev(touch, EV_ABS, code, v ^ 1); ev(touch, EV_ABS, code, v); }
static void pos(int x, int y) {
    abs2(ABS_MT_POSITION_X, rx(x)); abs2(ABS_MT_POSITION_Y, ry(y));
    abs2(ABS_X, rx(x)); abs2(ABS_Y, ry(y));
}
static long long down(int x, int y) {
    // a release first: the core's BTN_TOUCH may still be 1 (then a press would be dropped as a repeat)
    ev(touch, EV_ABS, ABS_MT_SLOT, 0); ev(touch, EV_ABS, ABS_MT_TRACKING_ID, -1); ev(touch, EV_KEY, BTN_TOUCH, 0);
    ev(touch, EV_SYN, SYN_REPORT, 0);
    ev(touch, EV_ABS, ABS_MT_SLOT, 0); ev(touch, EV_ABS, ABS_MT_TRACKING_ID, trackid++); pos(x, y);
    abs2(ABS_MT_PRESSURE, 60); abs2(ABS_MT_TOUCH_MAJOR, 6);
    ev(touch, EV_KEY, BTN_TOUCH, 1); abs2(ABS_PRESSURE, 60);
    long long t = now(); ev(touch, EV_SYN, SYN_REPORT, 0); return t;
}
static void up(void) {
    ev(touch, EV_ABS, ABS_MT_SLOT, 0); ev(touch, EV_ABS, ABS_MT_TRACKING_ID, -1);
    ev(touch, EV_KEY, BTN_TOUCH, 0); ev(touch, EV_ABS, ABS_PRESSURE, 0); ev(touch, EV_SYN, SYN_REPORT, 0);
}
static int keycode(const char* s) {
    if (!strcmp(s, "HOME")) return KEY_HOME; if (!strcmp(s, "BACK")) return KEY_BACK;
    if (!strcmp(s, "MENU")) return KEY_MENU; if (!strcmp(s, "POWER")) return KEY_END;
    return atoi(s);
}

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: heroui SCRIPT|-\n"); return 2; }
    FILE* f = strcmp(argv[1], "-") ? fopen(argv[1], "r") : stdin;
    if (!f) { perror(argv[1]); return 1; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    touch = findDev("synaptics-rmi-touchscreen", 0);
    if (touch >= 0) {
        struct input_absinfo a;
        ioctl(touch, EVIOCGABS(ABS_MT_POSITION_X), &a); tminx = a.minimum; tmaxx = a.maximum;
        ioctl(touch, EVIOCGABS(ABS_MT_POSITION_Y), &a); tminy = a.minimum; tmaxy = a.maximum;
    }
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char verb[16], a1[64]; int x0, y0, x1, y1, m, steps, hold;
        if (line[0] == '#' || sscanf(line, "%15s", verb) != 1) continue;
        if (!strcmp(verb, "tap") && sscanf(line, "%*s %d %d %d", &x0, &y0, &hold) >= 2) {
            if (sscanf(line, "%*s %*d %*d %d", &hold) != 1) hold = 80;
            long long t = down(x0, y0); ms(hold); up(); printf("tap %d,%d %lld\n", x0, y0, t);
        } else if (!strcmp(verb, "swipe") && sscanf(line, "%*s %d %d %d %d %d %d", &x0, &y0, &x1, &y1, &m, &steps) >= 5) {
            if (sscanf(line, "%*s %*d %*d %*d %*d %*d %d", &steps) != 1) steps = 15;
            long long t = down(x0, y0);
            for (int i = 1; i <= steps; i++) { ms(m / steps); pos(x0 + (x1 - x0) * i / steps, y0 + (y1 - y0) * i / steps); ev(touch, EV_SYN, SYN_REPORT, 0); }
            ms(20); up(); printf("swipe %d,%d-%d,%d %lld\n", x0, y0, x1, y1, t);
        } else if (!strcmp(verb, "key") && sscanf(line, "%*s %63s", a1) == 1) {
            if (sscanf(line, "%*s %*s %d", &hold) != 1) hold = 60;
            int code = keycode(a1), fd = findDev(NULL, code);
            if (fd < 0) { printf("key %s: no device\n", a1); continue; }
            long long t = now(); ev(fd, EV_KEY, code, 1); ev(fd, EV_SYN, SYN_REPORT, 0); ms(hold);
            ev(fd, EV_KEY, code, 0); ev(fd, EV_SYN, SYN_REPORT, 0); close(fd); printf("key %s %lld\n", a1, t);
        } else if (!strcmp(verb, "wait") && sscanf(line, "%*s %d", &m) == 1) {
            ms(m);
        } else if (!strcmp(verb, "mark") && sscanf(line, "%*s %63s", a1) == 1) {
            printf("mark %s %lld\n", a1, now());
        } else fprintf(stderr, "bad line: %s", line);
    }
    return 0;
}
