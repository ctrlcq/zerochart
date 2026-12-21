/* A recording served as if it were happening now, by zqd's own code. The first part is already
 * history when it starts, so testing an hour of it doesn't take an hour.
 *
 * usage: zqplay [-p port] [-H seconds of history] [-r speed] file.zq */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <time.h>
#include <unistd.h>

#include "../src/book.h"
#include "../src/serve.h"

#define SEC 1000000000LL

static volatile sig_atomic_t stop;
static void on_signal(int s) { stop = 1; }

static int64_t now(clockid_t c) {
    struct timespec t;
    clock_gettime(c, &t);
    return (int64_t)t.tv_sec * SEC + t.tv_nsec;
}

static struct {
    struct book book;
    struct past past;
    struct server srv;
    struct zq_event *snap, *msg;
    size_t snap_len, snap_cap, msg_cap;
    int64_t ts;
} z;

static size_t snapshot(void *ctx, const struct zq_event **ev) {
    z.snap_len = 0;
    size_t n = book_events(&z.book, z.ts, &z.snap, &z.snap_len, &z.snap_cap);
    *ev = z.snap;
    return n;
}

/* One message, moved in time by `shift`. How many events it was. */
static size_t play(const struct zq_event *e, size_t left, int64_t shift) {
    size_t n = 1;
    while (n < left && zq_flags(&e[n - 1]) & ZQ_MORE) n++;
    if (n > z.msg_cap) z.msg = realloc(z.msg, (z.msg_cap = n * 2) * sizeof *z.msg);
    memcpy(z.msg, e, n * sizeof *e);
    for (size_t i = 0; i < n; i++) {
        uint64_t id;
        int a = zq_action(&e[i]);
        z.msg[i].ts += shift;
        if (z.msg[i].ts > z.ts) z.ts = z.msg[i].ts;
        if (a == ZQ_R) book_clear(&z.book);
        if (a > ZQ_M) continue;
        book_set(&z.book, zq_side(&e[i]), e[i].price, a == ZQ_C ? 0 : e[i].size, &id);
        const struct level *l = book_find(&z.book, zq_side(&e[i]), e[i].price);
        if (l) memcpy(z.msg[i].id, &l->id, 7);      /* our book's ids, not the recording's */
    }
    serve_events(&z.srv, z.msg, n, now(CLOCK_REALTIME));
    past_add(&z.past, z.msg, n);
    if (past_due(&z.past, z.ts)) {
        const struct zq_event *b;
        size_t k = snapshot(NULL, &b);
        past_cut(&z.past, b, k);
    }
    return n;
}

int main(int argc, char **argv) {
    const char *port = "2620";
    double speed = 1;
    int history = 3600, opt;
    while ((opt = getopt(argc, argv, "p:H:r:")) != -1) {
        if (opt == 'p') port = optarg;
        else if (opt == 'H') history = atoi(optarg);
        else if (opt == 'r') speed = atof(optarg);
        else return 2;
    }
    struct zq_data d;
    if (optind >= argc || zq_load(&d, argv[optind]) || !d.count) {
        fprintf(stderr, "usage: zqplay [-p port] [-H seconds of history] [-r speed] file.zq\n");
        return 2;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    z.past.keep = (int64_t)history * SEC;
    book_clear(&z.book);
    z.srv.name = "binance:BTCUSDT";
    z.srv.json = strndup(d.json, d.json_len);
    z.srv.snapshot = snapshot;
    z.srv.past = &z.past;
    int ep = epoll_create1(0);
    if (serve_open(&z.srv, ep, "127.0.0.1", port)) { perror("zqplay"); return 1; }

    int64_t t0 = now(CLOCK_REALTIME), from = d.events[0].ts + z.past.keep, shift = t0 - from;
    size_t at = 0;
    while (at < d.count && d.events[at].ts < from) at += play(d.events + at, d.count - at, shift);
    int64_t started = now(CLOCK_REALTIME);
    fprintf(stderr, "zqplay: %zu events of history, ready after %.0f ms\n", at, (double)(started - t0) / 1e6);
    while (!stop) {
        int64_t t = t0 + (int64_t)((double)(now(CLOCK_REALTIME) - t0) * speed);
        while (at < d.count && d.events[at].ts + shift <= t) at += play(d.events + at, d.count - at, shift);
        serve_tick(&z.srv, now(CLOCK_MONOTONIC));
        struct epoll_event ev[16];
        int n = epoll_wait(ep, ev, 16, 1);
        for (int i = 0; i < n; i++) serve_ready(&z.srv, ev[i].data.ptr, ev[i].events);
        serve_reap(&z.srv);
    }
    return 0;
}
