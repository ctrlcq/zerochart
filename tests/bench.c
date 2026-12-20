/* Captures real Binance messages, then replays them through the handler over and over,
 * so the cost of the code shows up without the network or a sleeping CPU in the way. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../src/binance.h"

static int64_t now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

struct msg { char *p; size_t n; int depth; };

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 20;
    struct binance live;
    if (binance_open(&live, "BTCUSDT")) { fprintf(stderr, "bench: can't connect\n"); return 1; }

    size_t cap = 1 << 14, n = 0;
    struct msg *ms = malloc(cap * sizeof *ms);
    uint64_t first_U = 0;
    int64_t end = now() + (int64_t)seconds * 1000000000;
    while (now() < end && n < cap) {
        const char *m;
        size_t len;
        if (ws_read(&live.ws, &m, &len) || binance_handle(&live, m, len)) { fprintf(stderr, "bench: lost it\n"); return 1; }
        if (live.state != LIVE || live.kind == MSG_NONE) continue;
        if (live.kind == MSG_DEPTH && !first_U) first_U = live.first_u;
        if (!first_U) continue;
        ms[n].p = malloc(len);
        memcpy(ms[n].p, m, len);
        ms[n].n = len;
        ms[n].depth = live.kind == MSG_DEPTH;
        n++;
    }
    binance_close(&live);

    size_t depth_msgs = 0, bytes = 0;
    for (size_t i = 0; i < n; i++) { depth_msgs += ms[i].depth; bytes += ms[i].n; }

    struct binance b;
    memset(&b, 0, sizeof b);
    int64_t best = INT64_MAX;
    uint64_t levels = 0, events = 0;
    for (int round = 0; round < 200; round++) {
        book_clear(&b.book);
        b.state = LIVE;
        b.last_u = first_U - 1;
        levels = events = 0;
        int64_t t0 = now();
        for (size_t i = 0; i < n; i++) {
            if (binance_handle(&b, ms[i].p, ms[i].n)) { fprintf(stderr, "bench: replay failed\n"); return 1; }
            levels += b.ntouched[0] + b.ntouched[1];
            events += b.nev;
        }
        int64_t t = now() - t0;
        if (t < best) best = t;
    }
    printf("%zu messages (%zu depth, %.0f bytes avg), %llu levels, %llu events\n", n, depth_msgs,
           (double)bytes / n, (unsigned long long)levels, (unsigned long long)events);
    printf("warm: %.0f ns per message, %.1f ns per level, %.2f GB/s of JSON\n", (double)best / n,
           (double)best / levels, (double)bytes / best);
    return 0;
}
