// tapper DEV X Y [HOLD_MS] : inject one touch (multitouch protocol B, as the Hero's synaptics driver reports
// it) into DEV at raw coordinates X,Y, release after HOLD_MS (default 100). Prints the CLOCK_REALTIME of
// the DOWN event in seconds, for touch-to-photon latency against a webcam recording (stage 6, HWACCEL.md).
// `tapper now` prints CLOCK_REALTIME (Android 7.1's toybox date has no %N).
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static int fd;
static void ev(int type, int code, int value);
static void tap(int x, int y, int hold, struct timespec* t);
static void ev(int type, int code, int value) {
    struct input_event e;
    memset(&e, 0, sizeof(e));
    e.type = type; e.code = code; e.value = value;
    if (write(fd, &e, sizeof(e)) != sizeof(e)) perror("write");
}
int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "now")) {   // the clock the DOWN time uses (toybox date has no %N)
        struct timespec n;
        clock_gettime(CLOCK_REALTIME, &n);
        printf("%ld.%06ld\n", (long)n.tv_sec, n.tv_nsec / 1000);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "serve")) {
        // one process for a whole latency run: process start-up from the SD card took ~180 ms per
        // command (s6-b15), which made the host-phone clock offset uncertain by +-90 ms.
        //   now        -> "now <CLOCK_REALTIME>"
        //   tap X Y H  -> "down <CLOCK_REALTIME of the DOWN event>"
        //   quit
        fd = open(argv[2], O_WRONLY | O_CLOEXEC);
        if (fd < 0) { perror(argv[2]); return 1; }
        setvbuf(stdout, NULL, _IONBF, 0);
        printf("ready\n");
        char line[128];
        while (fgets(line, sizeof(line), stdin)) {
            struct timespec t;
            int x, y, h;
            if (!strncmp(line, "now", 3)) {
                clock_gettime(CLOCK_REALTIME, &t);
                printf("now %ld.%06ld\n", (long)t.tv_sec, t.tv_nsec / 1000);
            } else if (sscanf(line, "tap %d %d %d", &x, &y, &h) == 3) {
                tap(x, y, h, &t);
            } else if (!strncmp(line, "quit", 4)) {
                break;
            }
        }
        close(fd);
        return 0;
    }
    if (argc < 4) { fprintf(stderr, "usage: tapper DEV X Y [HOLD_MS] | tapper now | tapper serve DEV\n"); return 2; }
    int x = atoi(argv[2]), y = atoi(argv[3]), hold = argc > 4 ? atoi(argv[4]) : 100;
    fd = open(argv[1], O_WRONLY | O_CLOEXEC);
    if (fd < 0) { perror(argv[1]); return 1; }
    struct timespec t;
    tap(x, y, hold, &t);
    close(fd);
    return 0;
}

static void tap(int x, int y, int hold, struct timespec* t) {
    ev(EV_ABS, ABS_MT_TRACKING_ID, 77); ev(EV_ABS, ABS_MT_POSITION_X, x); ev(EV_ABS, ABS_MT_POSITION_Y, y);
    ev(EV_ABS, ABS_MT_PRESSURE, 60); ev(EV_ABS, ABS_MT_TOUCH_MAJOR, 60);
    ev(EV_KEY, BTN_TOUCH, 1); ev(EV_ABS, ABS_X, x); ev(EV_ABS, ABS_Y, y); ev(EV_ABS, ABS_PRESSURE, 60);
    clock_gettime(CLOCK_REALTIME, t);
    ev(EV_SYN, SYN_REPORT, 0);
    printf("down %ld.%06ld\n", (long)t->tv_sec, t->tv_nsec / 1000);
    fflush(stdout);
    usleep(hold * 1000);
    ev(EV_ABS, ABS_MT_TRACKING_ID, -1); ev(EV_KEY, BTN_TOUCH, 0); ev(EV_ABS, ABS_PRESSURE, 0);
    ev(EV_SYN, SYN_REPORT, 0);
}
