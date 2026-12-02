// membw [MB] : memory bandwidth on the phone (stage 6, D54: the memory bus runs at 61.44 MHz on 7.3).
// memcpy, memset and a 32-bit read loop over SIZE MB buffers (default 4, well beyond the 32 KB cache),
// best of 5 runs each, in MB/s.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
int main(int argc, char** argv) {
    size_t mb = argc > 1 ? (size_t)atoi(argv[1]) : 4, n = mb << 20;
    uint8_t *a = malloc(n), *b = malloc(n);
    memset(a, 1, n); memset(b, 2, n);
    double best_cpy = 0, best_set = 0, best_rd = 0; volatile uint32_t sink = 0;
    for (int r = 0; r < 5; r++) {
        double t = now(); memcpy(b, a, n); t = now() - t; if (n / t > best_cpy) best_cpy = n / t;
        t = now(); memset(a, r, n); t = now() - t; if (n / t > best_set) best_set = n / t;
        t = now(); uint32_t s = 0; const uint32_t* p = (const uint32_t*)b;
        for (size_t i = 0; i < n / 4; i += 8) s += p[i] + p[i + 1] + p[i + 2] + p[i + 3] + p[i + 4] + p[i + 5] + p[i + 6] + p[i + 7];
        t = now() - t; sink += s; if (n / t > best_rd) best_rd = n / t;
    }
    printf("membw %zu MB: memcpy %.1f MB/s, memset %.1f MB/s, read %.1f MB/s\n", mb, best_cpy / 1e6, best_set / 1e6, best_rd / 1e6);
    return sink == 12345;
}
