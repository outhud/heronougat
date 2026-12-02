// hwcswipe DEV X0 Y0 X1 Y1 MS STEPS [REPEAT] [GAP_MS] [BACK] : inject touch swipes (multitouch protocol B as
// the Hero's synaptics driver reports it, like stage6/tools/tapper) from raw X0,Y0 to X1,Y1 over MS
// milliseconds in STEPS moves, REPEAT times, GAP_MS apart. BACK=1 makes every second swipe go the other way
// (open and close the notification shade). One native process: `input swipe` starts a Java VM per call,
// which would compete with what is being measured (D47). Prints one line per swipe (CLOCK_MONOTONIC ms).
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int fd;
static void ev(int type, int code, int value) {
    struct input_event e;
    memset(&e, 0, sizeof(e));
    e.type = type; e.code = code; e.value = value;
    if (write(fd, &e, sizeof(e)) != sizeof(e)) perror("write");
}
static void pos(int x, int y) {
    ev(EV_ABS, ABS_MT_POSITION_X, x); ev(EV_ABS, ABS_MT_POSITION_Y, y);
    ev(EV_ABS, ABS_X, x); ev(EV_ABS, ABS_Y, y);
}
static long ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000L + t.tv_nsec / 1000000; }

static void swipe(int x0, int y0, int x1, int y1, int dur, int steps) {
    ev(EV_ABS, ABS_MT_TRACKING_ID, 78); pos(x0, y0);
    ev(EV_ABS, ABS_MT_PRESSURE, 60); ev(EV_ABS, ABS_MT_TOUCH_MAJOR, 60);
    ev(EV_KEY, BTN_TOUCH, 1); ev(EV_ABS, ABS_PRESSURE, 60); ev(EV_SYN, SYN_REPORT, 0);
    for (int i = 1; i <= steps; i++) {
        usleep(dur * 1000 / steps);
        pos(x0 + (x1 - x0) * i / steps, y0 + (y1 - y0) * i / steps); ev(EV_SYN, SYN_REPORT, 0);
    }
    usleep(20000);
    ev(EV_ABS, ABS_MT_TRACKING_ID, -1); ev(EV_KEY, BTN_TOUCH, 0); ev(EV_ABS, ABS_PRESSURE, 0);
    ev(EV_SYN, SYN_REPORT, 0);
}

int main(int argc, char** argv) {
    if (argc < 8) { fprintf(stderr, "usage: hwcswipe DEV X0 Y0 X1 Y1 MS STEPS [REPEAT] [GAP_MS] [BACK]\n"); return 2; }
    int x0 = atoi(argv[2]), y0 = atoi(argv[3]), x1 = atoi(argv[4]), y1 = atoi(argv[5]);
    int dur = atoi(argv[6]), steps = atoi(argv[7]);
    int rep = argc > 8 ? atoi(argv[8]) : 1, gap = argc > 9 ? atoi(argv[9]) : 1000, back = argc > 10 && atoi(argv[10]);
    if (steps < 1 || dur < 1) return 2;
    fd = open(argv[1], O_WRONLY | O_CLOEXEC);
    if (fd < 0) { perror(argv[1]); return 1; }
    setvbuf(stdout, NULL, _IONBF, 0);
    for (int r = 0; r < rep; r++) {
        long t = ms();
        if (back && (r & 1)) swipe(x1, y1, x0, y0, dur, steps); else swipe(x0, y0, x1, y1, dur, steps);
        printf("swipe %d at %ld ms\n", r, t);
        if (r + 1 < rep) usleep(gap * 1000);
    }
    close(fd);
    return 0;
}
