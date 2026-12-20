#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "binance.h"

#define VERSION "0.0.1"
#define DAY_NS 86400000000000LL

static volatile sig_atomic_t stop;
static void on_signal(int s) {
    static const char msg[] = "\nzqd: stopping (again to quit right away)\n";
    if (s != SIGALRM) write(2, msg, sizeof msg - 1);
    stop = 1;
}

/* mkdir -p */
static int make_dir(const char *dir) {
    char p[4096];
    if (snprintf(p, sizeof p, "%s", dir) >= (int)sizeof p) return -1;
    for (char *s = p + 1;; s++) {
        if (*s != '/' && *s) continue;
        char c = *s;
        *s = 0;
        if (mkdir(p, 0755) && errno != EEXIST) return -1;
        if (!(*s = c)) return 0;
    }
}

static int64_t now(clockid_t clock) {
    struct timespec t;
    clock_gettime(clock, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* 10 ns buckets up to 1 ms */
#define BUCKETS 100000
struct hist { uint64_t n[BUCKETS + 1], total; int64_t max; };

static void hist_add(struct hist *h, int64_t ns) {
    int64_t i = ns < 0 ? 0 : ns / 10;
    h->n[i > BUCKETS ? BUCKETS : i]++;
    h->total++;
    if (ns > h->max) h->max = ns;
}

static double hist_pct(const struct hist *h, double p) {
    uint64_t want = (uint64_t)ceil(p * h->total), seen = 0;
    for (int i = 0; i <= BUCKETS; i++)
        if ((seen += h->n[i]) >= want && want) return i * 10 + 5;
    return 0;
}

static const char *fmt_ns(double ns, char *buf) {
    if (ns < 1000) snprintf(buf, 16, "%.0f ns", ns);
    else if (ns < 1e6) snprintf(buf, 16, "%.2f µs", ns / 1e3);
    else snprintf(buf, 16, "%.1f ms", ns / 1e6);
    return buf;
}

/* ---- recording: one file per UTC day */

static struct {
    const char *dir, *symbol, *json;
    struct zq_file f;
    int64_t day;
} rec;

static int rec_open(int64_t day) {
    time_t t = (time_t)(day * 86400);
    struct tm tm;
    gmtime_r(&t, &tm);
    char path[4096];
    for (int n = 1; n < 100; n++) {
        int w = n == 1 ? snprintf(path, sizeof path, "%s/%s-%04d-%02d-%02d.zq", rec.dir, rec.symbol,
                                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday)
                       : snprintf(path, sizeof path, "%s/%s-%04d-%02d-%02d.%d.zq", rec.dir, rec.symbol,
                                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, n);
        if (w >= (int)sizeof path) return -1;
        if (!zq_create(&rec.f, path, rec.json)) {
            rec.day = day;
            fprintf(stderr, "zqd: recording to %s\n", path);
            return 0;
        }
        if (errno != EEXIST) break;
    }
    fprintf(stderr, "zqd: can't create a file in %s: %s\n", rec.dir, strerror(errno));
    return -1;
}

static int rec_write(struct binance *b) {
    if (!b->nev) return 0;
    int64_t day = b->ev[0].ts / DAY_NS;
    if (!rec.f.f) return rec_open(day) ? -1 : (zq_write(&rec.f, b->ev, b->nev), 0);
    if (day == rec.day) return zq_write(&rec.f, b->ev, b->nev), 0;

    /* A new day starts with the whole book, so it never needs yesterday. The snapshot is
     * the book after this message, so only its trades still need writing. */
    zq_close(&rec.f);
    if (rec_open(day)) return -1;
    size_t n = b->nev;
    if (zq_action(&b->ev[0]) != ZQ_R) {
        binance_snapshot_events(b, b->ev[0].ts);
        zq_write(&rec.f, b->ev + n, b->nev - n);
        for (size_t i = 0; i < n; i++)
            if (zq_action(&b->ev[i]) == ZQ_T) zq_write(&rec.f, &b->ev[i], 1);
    } else {
        zq_write(&rec.f, b->ev, n);
    }
    b->nev = n;
    return 0;
}

/* ---- checking our book against Binance's own */

static int was_touched(const struct binance *b, int side, double px) {
    for (size_t i = 0; i < b->ntouched[side]; i++)
        if (b->touched[side][i] == px) return 1;
    return 0;
}

/* Called with the message that took the book past the REST snapshot. Every level that
 * changed between the two is in that message, so everything else has to match exactly. */
static void check_book(const struct binance *b, const struct rest_book *rb) {
    size_t compared = 0, wrong = 0, extra = 0;
    for (int s = 0; s < 2; s++) {
        double edge = rb->px[s][rb->n[s] - 1];
        if (s == ZQ_BID && edge < b->floor_bid) edge = b->floor_bid;
        if (s == ZQ_ASK && edge > b->ceil_ask) edge = b->ceil_ask;
        size_t matched = 0, ours = 0;
        for (size_t i = 0; i < rb->n[s]; i++) {
            double px = rb->px[s][i];
            if ((s == ZQ_BID ? px < edge : px > edge) || was_touched(b, s, px)) continue;
            const struct level *l = book_find(&b->book, s, px);
            compared++;
            if (l && l->size == rb->sz[s][i]) matched++;
            else wrong++;
        }
        const struct side_map *m = &b->book.side[s];
        for (size_t i = 0; i < m->cap; i++) {
            const struct level *l = &m->t[i];
            if (!l->id || l->size == 0 || (s == ZQ_BID ? l->price < edge : l->price > edge)) continue;
            if (!was_touched(b, s, l->price)) ours++;
        }
        if (ours > matched + 0) extra += ours - matched;
    }

    double bid = -INFINITY, ask = INFINITY;
    for (int s = 0; s < 2; s++) {
        const struct side_map *m = &b->book.side[s];
        for (size_t i = 0; i < m->cap; i++) {
            const struct level *l = &m->t[i];
            if (!l->id || l->size == 0) continue;
            if (s == ZQ_BID && l->price > bid) bid = l->price;
            if (s == ZQ_ASK && l->price < ask) ask = l->price;
        }
    }
    fprintf(stderr, "zqd: check at update %llu: %zu levels compared, %zu wrong, %zu extra, best %.2f / %.2f%s\n",
            (unsigned long long)b->final_u, compared, wrong, extra, bid, ask,
            !wrong && !extra && bid < ask ? "  ok" : "  MISMATCH");
}

static void usage(FILE *f) {
    fprintf(f,
            "usage: zqd [-o dir] [-c seconds] [-t seconds] [symbol]\n"
            "  -o dir      where to record .zq files (default: .)\n"
            "  -c seconds  check the book against Binance's every so often\n"
            "  -t seconds  stop after this long\n"
            "  symbol      a Binance spot symbol (default: BTCUSDT)\n");
}

int main(int argc, char **argv) {
    int check_every = 0, run_for = 0, opt;
    rec.dir = ".";
    while ((opt = getopt(argc, argv, "o:c:t:hv")) != -1) {
        switch (opt) {
        case 'o': rec.dir = optarg; break;
        case 'c': check_every = atoi(optarg); break;
        case 't': run_for = atoi(optarg); break;
        case 'v': puts("zqd " VERSION); return 0;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    struct binance b;
    char symbol[32] = "BTCUSDT";
    if (optind < argc) {
        size_t i;
        for (i = 0; argv[optind][i] && i < sizeof symbol - 1; i++)
            symbol[i] = (char)(argv[optind][i] >= 'a' && argv[optind][i] <= 'z' ? argv[optind][i] - 32 : argv[optind][i]);
        symbol[i] = 0;
    }
    rec.symbol = symbol;

    if (make_dir(rec.dir)) {
        fprintf(stderr, "zqd: can't make %s: %s\n", rec.dir, strerror(errno));
        return 1;
    }
    /* No SA_RESTART, so a signal ends a blocking read. SA_RESETHAND, so a second one kills. */
    struct sigaction sa = { .sa_handler = on_signal, .sa_flags = SA_RESETHAND };
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    if (run_for) {
        sigaction(SIGALRM, &sa, NULL);
        alarm(run_for);
    }

    static char json[1024];
    if (binance_symbol_json(symbol, json, sizeof json)) {
        fprintf(stderr, "zqd: couldn't get %s from Binance\n", symbol);
        return 1;
    }
    rec.json = json;

    static struct hist depth_h, trade_h, net_h;
    uint64_t msgs = 0, events = 0;
    int64_t last_report = now(CLOCK_MONOTONIC), last_check = last_report, last_flush = last_report;
    struct rest_book rb = { 0 };
    int checking = 0, backoff = 1;
    int64_t blocked_until = 0;

    while (!stop) {
        if (binance_open(&b, symbol)) {
            fprintf(stderr, "zqd: can't connect, trying again in %d s\n", backoff);
            sleep(backoff);
            if (backoff < 60) backoff *= 2;
            continue;
        }
        fprintf(stderr, "zqd: connected, streaming %s\n", symbol);
        while (!stop) {
            const char *m;
            size_t n;
            if (ws_read(&b.ws, &m, &n)) break;
            int64_t t0 = now(CLOCK_MONOTONIC), recv = now(CLOCK_REALTIME);
            int was_live = b.state == LIVE;      /* otherwise it waited on the REST snapshot */
            if (binance_handle(&b, m, n)) break;
            int64_t t1 = now(CLOCK_MONOTONIC);
            backoff = 1;
            msgs++;
            events += b.nev;
            if (b.kind == MSG_DEPTH && was_live && b.state == LIVE) hist_add(&depth_h, t1 - t0);
            if (b.kind == MSG_TRADE) hist_add(&trade_h, t1 - t0);
            if (!was_live) blocked_until = recv;
            /* in 0.1 ms. Skips what queued up while we were busy downloading a book */
            if (b.kind == MSG_TRADE && b.exch_ts > blocked_until) hist_add(&net_h, (recv - b.exch_ts) / 10000);
            if (rec_write(&b)) { stop = 1; break; }
            if (t1 - last_flush >= 1000000000) {      /* a crash loses a second at most */
                fflush(rec.f.f);
                last_flush = t1;
            }

            if (checking && b.kind == MSG_DEPTH && b.state == LIVE) {
                if (b.final_u > rb.last_id) {
                    if (b.first_u <= rb.last_id + 1) check_book(&b, &rb);
                    else fprintf(stderr, "zqd: check skipped, the book was already past the snapshot\n");
                    rest_book_free(&rb);
                    checking = 0;
                }
            } else if (check_every && b.state == LIVE && t1 - last_check > check_every * 1000000000LL) {
                last_check = t1;
                checking = !binance_rest_book(symbol, &rb);
                blocked_until = now(CLOCK_REALTIME);
            }

            if (t1 - last_report >= 10000000000LL) {
                char a[16], c[16], d[16], e[16];
                fprintf(stderr, "zqd: %llu msgs, %llu events | depth msg %s p50, %s p99, %s max | trade %s p50 | "
                                "exchange to us ~%.1f ms | resyncs %llu\n",
                        (unsigned long long)msgs, (unsigned long long)events,
                        fmt_ns(hist_pct(&depth_h, .5), a), fmt_ns(hist_pct(&depth_h, .99), c),
                        fmt_ns(depth_h.max, d), fmt_ns(hist_pct(&trade_h, .5), e),
                        hist_pct(&net_h, .5) / 100, (unsigned long long)b.resyncs);
                last_report = t1;
            }
        }
        binance_close(&b);
        if (!stop) fprintf(stderr, "zqd: disconnected, reconnecting\n");
    }
    rest_book_free(&rb);
    zq_close(&rec.f);
    return 0;
}
