#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include "binance.h"
#include "serve.h"

#define VERSION "0.0.2"
#define DAY_NS 86400000000000LL
#define SEC 1000000000LL

static volatile sig_atomic_t stop;
static int failed;              /* why it stopped: the exit code */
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
    return (int64_t)t.tv_sec * SEC + t.tv_nsec;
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
    int64_t day, retry_at;
    int64_t keep;               /* days, 0 for all of them */
    int off;                   /* the disk's full or broken: still serving, not recording */
} rec;

#define PER_DAY 100             /* files: one more every start */

/* The n-th file of a day, from 1. */
static int rec_path(char *path, size_t cap, int64_t day, int n) {
    time_t t = (time_t)(day * 86400);
    struct tm tm;
    gmtime_r(&t, &tm);
    char nth[16] = "";
    if (n > 1) snprintf(nth, sizeof nth, ".%d", n);
    return snprintf(path, cap, "%s/%s-%04d-%02d-%02d%s.zq", rec.dir, rec.symbol, tm.tm_year + 1900, tm.tm_mon + 1,
                    tm.tm_mday, nth) < (int)cap ? 0 : -1;
}

static int rec_open(int64_t day) {
    char path[4096];
    for (int n = 1; n < PER_DAY; n++) {
        if (rec_path(path, sizeof path, day, n)) return -1;
        if (!zq_create(&rec.f, path, rec.json)) {
            rec.day = day;
            fprintf(stderr, "zqd: recording to %s\n", path);
            return 0;
        }
        if (errno != EEXIST) break;
    }
    return -1;
}

/* Deletes this coin's days from before -k. Only names rec_path would give: the rest isn't ours. */
static void *clean(void *today) {
    int64_t first = (int64_t)(intptr_t)today - rec.keep;
    size_t len = strlen(rec.symbol);
    DIR *d = opendir(rec.dir);
    for (struct dirent *e; d && (e = readdir(d));) {
        char path[4096];
        struct tm tm = { 0 };
        int n = 1;
        if (strncmp(e->d_name, rec.symbol, len) ||
            sscanf(e->d_name + len, "-%4d-%2d-%2d.%2d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &n) < 3) continue;
        tm.tm_year -= 1900;
        tm.tm_mon--;
        int64_t day = timegm(&tm) / 86400;
        if (day >= first || rec_path(path, sizeof path, day, n) || strcmp(path + strlen(rec.dir) + 1, e->d_name)) continue;
        if (unlink(path)) fprintf(stderr, "zqd: can't delete %s: %s\n", path, strerror(errno));
        else fprintf(stderr, "zqd: deleted %s\n", path);
    }
    if (d) closedir(d);
    return NULL;
}

/* In a thread: a big file takes 50 ms, and the market doesn't wait. */
static void rec_clean(int64_t today) {
    pthread_t t;
    if (rec.keep && !pthread_create(&t, NULL, clean, (void *)(intptr_t)today)) pthread_detach(t);
}

/* Recording never takes the last bit of the disk: other programs break without it. */
static int rec_room(void) {
    struct statvfs v;
    uint64_t most = rec.off ? 1 << 30 : 1 << 29;        /* stops at 512 MB, goes on at 1 GB */
    return statvfs(rec.dir, &v) || (uint64_t)v.f_bavail * v.f_frsize > most;
}

static void rec_stop(int64_t t, const char *why) {
    if (rec.f.f) fclose(rec.f.f);       /* like a crash would leave it: still reads fine */
    rec.f.f = NULL;
    rec.retry_at = t + 10 * SEC;
    if (!rec.off) fprintf(stderr, "zqd: not recording to %s: %s\n", rec.dir, why);
    rec.off = 1;
}

/* What's written so far goes to the disk. Every second, so a crash loses that at most. */
static void rec_flush(int64_t t) {
    if (!rec.f.f) return;
    if (fflush(rec.f.f) || ferror(rec.f.f)) rec_stop(t, strerror(errno));
    else if (!rec_room()) rec_stop(t, "the disk is almost full");
}

/* -1: it couldn't even start. */
static int rec_write(struct binance *b, int64_t t) {
    if (!b->nev) return 0;
    int64_t day = b->ev[0].ts / DAY_NS;
    if (rec.f.f && day <= rec.day)      /* a trade can come a few ms after midnight's first depth update */
        return zq_write(&rec.f, b->ev, b->nev), 0;
    if (rec.f.f) zq_close(&rec.f);
    if (t < rec.retry_at) return 0;
    rec_clean(day);                     /* first: it can make the room */
    if (!rec_room()) return rec_stop(t, "the disk is almost full"), 0;
    if (rec_open(day)) return rec_stop(t, strerror(errno)), rec.day ? 0 : -1;
    rec.off = 0;

    /* Every file starts with the whole book, so a new day never needs yesterday. The snapshot is
     * the book after this message, so only its trades still need writing. */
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

static int by_start(const void *a, const void *b) {
    int64_t x = ((const struct zq_data *)a)->events->ts, y = ((const struct zq_data *)b)->events->ts;
    return (x > y) - (x < y);
}

/* What the last runs recorded is history too. Every file that reaches into it, in order. */
static int reload(struct past *p, int64_t t) {
    static struct zq_data d[2 * PER_DAY];
    int64_t from = t - p->keep, t0 = now(CLOCK_MONOTONIC);
    size_t files = 0, events = 0;
    int bad = 0;
    for (int64_t day = from / DAY_NS; p->keep > 0 && day <= t / DAY_NS; day++)
        for (int n = 1; n < PER_DAY && files < sizeof d / sizeof *d; n++) {
            char path[4096];
            struct zq_data *f = &d[files];
            if (rec_path(path, sizeof path, day, n) || zq_load(f, path)) continue;
            if (f->count && zq_action(f->events) == ZQ_R && f->events[f->count - 1].ts >= from) files++;
            else zq_unload(f);
        }
    qsort(d, files, sizeof *d, by_start);
    for (size_t i = 0; i < files; i++) {        /* two at once were two relays: the newer one goes on */
        if (!bad) bad = past_load(p, d[i].events, d[i].count, from, i + 1 < files ? d[i + 1].events->ts : t);
        zq_unload(&d[i]);
    }
    for (const struct seg *g = p->oldest; g; g = g->next) events += g->n;
    if (events) fprintf(stderr, "zqd: %.0f min of history from %zu file%s, %zu events in %.0f ms\n",
                        (double)(t - p->oldest->ev[0].ts) / 6e10, files, files == 1 ? "" : "s", events,
                        (double)(now(CLOCK_MONOTONIC) - t0) / 1e6);
    return bad;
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
        if (ours > matched) extra += ours - matched;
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

/* ---- the relay */

static struct {
    struct binance b;
    struct server srv;
    struct past past;
    int epfd, connected, backoff, pinged, check_every, checking;
    int64_t reconnect_at, live_at, heard_at, book_at, last_check, last_flush, last_report, report_every, blocked_until;
    struct rest_book rb;
    char symbol[32], name[48];
    struct zq_event *snap;
    size_t snap_len, snap_cap;
    uint64_t msgs, events;
    struct hist depth_h, trade_h, net_h, relay_h;
} z;
static int feed_tag;            /* epoll's pointer for the Binance socket */

static size_t snapshot(void *ctx, const struct zq_event **ev) {
    if (!z.connected || z.b.state != LIVE) return 0;
    z.snap_len = 0;
    size_t n = book_events(&z.b.book, z.b.last_ts, &z.snap, &z.snap_len, &z.snap_cap);
    *ev = z.snap;
    return n;
}

/* The next try: right away if it went well for a while, else later every time. Binance bans you for
 * too many. */
static void feed_retry(const char *why) {
    int64_t t = now(CLOCK_MONOTONIC);
    if (z.live_at && t - z.live_at > 10 * SEC) z.backoff = 0;
    z.live_at = 0;
    z.reconnect_at = t + z.backoff * SEC;
    if (!stop) fprintf(stderr, z.backoff ? "zqd: %s, trying again in %d s\n" : "zqd: %s, reconnecting\n", why, z.backoff);
    z.backoff = !z.backoff ? 1 : z.backoff < 16 ? z.backoff * 2 : 30;
}

static void feed_connect(void) {
    if (binance_open(&z.b, z.symbol)) {
        feed_retry("can't connect");
        return;
    }
    conn_nonblock(&z.b.ws);
    struct epoll_event e = { .events = EPOLLIN, .data.ptr = &feed_tag };
    epoll_ctl(z.epfd, EPOLL_CTL_ADD, z.b.ws.fd, &e);
    z.connected = 1;
    z.pinged = 0;
    z.heard_at = now(CLOCK_MONOTONIC);
    z.book_at = z.heard_at + SEC;
    fprintf(stderr, "zqd: connected, streaming %s\n", z.symbol);
}

static void feed_lost(const char *why) {
    binance_close(&z.b);            /* closing the socket also takes it out of epoll */
    z.connected = 0;
    feed_retry(why);
}

/* A dead network says nothing, and neither does a quiet market. Only one of them answers a ping.
 * Clients say there's no data after 5 seconds without an answer. */
static void feed_check(int64_t t) {
    if (!z.connected || t - z.heard_at < 3 * SEC) return;
    if (t - z.heard_at > 10 * SEC) feed_lost("Binance went silent");
    else if (!z.pinged && ws_ping(&z.b.ws)) feed_lost("disconnected");
    z.pinged = 1;
}

/* Reading history starts at a full book, so it gets a new one every few minutes. */
static int keep_past(void) {
    if (past_add(&z.past, z.b.ev, z.b.nev)) return -1;
    if (z.b.kind != MSG_DEPTH || !past_due(&z.past, z.b.last_ts)) return 0;
    const struct zq_event *ev = NULL;
    size_t n = snapshot(NULL, &ev);
    return past_cut(&z.past, ev, n);
}

/* What came in at t0 is events now: off to the clients, the history and the disk. */
static void pass_on(int64_t t0, int64_t recv, int was_live) {
    int64_t t1 = now(CLOCK_MONOTONIC);
    serve_events(&z.srv, z.b.ev, z.b.nev, recv);    /* clients first, the disk can wait */
    int64_t t2 = now(CLOCK_MONOTONIC);
    if (keep_past()) {
        fprintf(stderr, "zqd: out of memory for history\n");
        stop = failed = 1;
        return;
    }

    z.msgs++;
    z.events += z.b.nev;
    int timed = was_live && z.b.state == LIVE;
    if (z.b.kind == MSG_DEPTH && timed) hist_add(&z.depth_h, t1 - t0);
    if (z.b.kind == MSG_TRADE) hist_add(&z.trade_h, t1 - t0);
    if (timed && z.b.nev && serve_subscribers(&z.srv)) hist_add(&z.relay_h, t2 - t0);
    if (!was_live) z.blocked_until = recv;
    if (!z.live_at && z.b.state == LIVE) z.live_at = t2;
    /* in 0.1 ms. Skips what queued up while we were busy downloading a book */
    if (z.b.kind == MSG_TRADE && z.b.exch_ts > z.blocked_until) hist_add(&z.net_h, (recv - z.b.exch_ts) / 10000);

    if (rec_write(&z.b, t2)) { stop = failed = 1; return; }
    if (t2 - z.last_flush >= SEC) {
        rec_flush(t2);
        z.last_flush = t2;
    }

    if (z.checking && z.b.kind == MSG_DEPTH && z.b.state == LIVE) {
        if (z.b.final_u > z.rb.last_id) {
            if (z.b.first_u <= z.rb.last_id + 1) check_book(&z.b, &z.rb);
            else fprintf(stderr, "zqd: check skipped, the book was already past the snapshot\n");
            rest_book_free(&z.rb);
            z.checking = 0;
        }
    } else if (z.check_every && z.b.state == LIVE && t2 - z.last_check > z.check_every * SEC) {
        z.last_check = t2;
        z.checking = !binance_rest_book(z.symbol, &z.rb);
        z.blocked_until = now(CLOCK_REALTIME);
    }
}

static void on_message(const char *m, size_t n) {
    int64_t t0 = now(CLOCK_MONOTONIC), recv = now(CLOCK_REALTIME);
    int was_live = z.b.state == LIVE;           /* otherwise it waited on the REST snapshot */
    if (binance_handle(&z.b, m, n)) feed_lost("couldn't get the book");
    else pass_on(t0, recv, was_live);
}

/* The first change to the book makes us get all of it. On a quiet coin that can take minutes, so
 * after a second we don't wait for it. One that isn't traded any more never gets a book. */
static void quiet_book(int64_t t) {
    if (!z.connected || z.b.state != NEED_SNAPSHOT || t < z.book_at) return;
    z.book_at = t + 60 * SEC;
    int64_t recv = now(CLOCK_REALTIME);
    if (!binance_quiet_book(&z.b, recv)) pass_on(t, recv, 0);
}

/* Everything Binance has sent, until there's nothing complete left. */
static void on_feed(void) {
    while (z.connected && !stop) {
        const char *m;
        size_t n;
        int r = ws_read(&z.b.ws, &m, &n);
        if (r == 1) break;
        if (r < 0) { feed_lost("disconnected"); return; }
        on_message(m, n);
    }
    z.heard_at = now(CLOCK_MONOTONIC);
    z.srv.heard = now(CLOCK_REALTIME);
    z.pinged = 0;
}

static void report(int64_t t) {
    if (t - z.last_report < z.report_every) return;
    z.last_report = t;
    char a[16], b[16], c[16], d[16], e[16];
    fprintf(stderr, "zqd: %llu msgs, %llu events | depth %s p50, %s p99 | trade %s p50 | exchange to us ~%.1f ms | "
                    "resyncs %llu\n",
            (unsigned long long)z.msgs, (unsigned long long)z.events, fmt_ns(hist_pct(&z.depth_h, .5), a),
            fmt_ns(hist_pct(&z.depth_h, .99), b), fmt_ns(hist_pct(&z.trade_h, .5), c), hist_pct(&z.net_h, .5) / 100,
            (unsigned long long)z.b.resyncs);
    if (z.srv.n || z.relay_h.total)
        fprintf(stderr, "zqd: %zu clients, %zu subscribed | message in to sent to all: %s p50, %s p99 | dropped %llu slow\n",
                z.srv.n, serve_subscribers(&z.srv), fmt_ns(hist_pct(&z.relay_h, .5), d),
                fmt_ns(hist_pct(&z.relay_h, .99), e), (unsigned long long)z.srv.too_slow);
}

static void usage(FILE *f) {
    fprintf(f,
            "usage: zqd [-o dir] [-k days] [-l addr] [-p port] [-H seconds] [-s] [-c seconds] [-t seconds] [symbol]\n"
            "  -o dir      where to record .zq files (default: ~/.local/share/zerochart)\n"
            "  -k days     delete this symbol's recordings once they're older (default: keep them all)\n"
            "  -l addr     address to serve on (default: 127.0.0.1, this machine only)\n"
            "  -p port     port to serve on (default: " ZQ_PORT ")\n"
            "  -H seconds  history to keep in memory for clients (default: 3600, 0 for none)\n"
            "  -s          spin instead of sleeping between messages: lower latency, one core at 100%%\n"
            "  -c seconds  check the book against Binance's every so often\n"
            "  -t seconds  stop after this long\n"
            "  -h, -V      this help, the version\n"
            "  symbol      a Binance spot symbol (default: BTCUSDT)\n");
}

int main(int argc, char **argv) {
    int run_for = 0, spin = 0, opt;
    const char *addr = "127.0.0.1", *port = ZQ_PORT;
    static char dir[4096];
    const char *data = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    if (data && *data) snprintf(dir, sizeof dir, "%s/zerochart", data);
    else snprintf(dir, sizeof dir, "%s/.local/share/zerochart", home ? home : ".");
    rec.dir = dir;
    z.report_every = isatty(2) ? 10 * SEC : 3600 * SEC;     /* a log doesn't need it that often */
    z.past.keep = 3600 * SEC;
    while ((opt = getopt(argc, argv, "o:k:l:p:H:sc:t:hvV")) != -1) {
        char *end;
        switch (opt) {
        case 'o': rec.dir = optarg; break;
        case 'k':                               /* it deletes, so no guessing what was meant */
            rec.keep = strtol(optarg, &end, 10);
            if (*end || rec.keep < 1) { fprintf(stderr, "zqd: -k takes a number of days, at least 1\n"); return 2; }
            break;
        case 'l': addr = optarg; break;
        case 'p': port = optarg; break;
        case 'H': z.past.keep = atoi(optarg) * SEC; break;
        case 's': spin = 1; break;
        case 'c': z.check_every = atoi(optarg); break;
        case 't': run_for = atoi(optarg); break;
        case 'v': case 'V': puts("zqd " VERSION); return 0;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    strcpy(z.symbol, "BTCUSDT");
    if (optind < argc) {
        size_t i;
        for (i = 0; argv[optind][i] && i < sizeof z.symbol - 1; i++)
            z.symbol[i] = (char)(argv[optind][i] >= 'a' && argv[optind][i] <= 'z' ? argv[optind][i] - 32 : argv[optind][i]);
        z.symbol[i] = 0;
    }
    snprintf(z.name, sizeof z.name, "binance:%s", z.symbol);
    rec.symbol = z.symbol;

    if (make_dir(rec.dir)) {
        fprintf(stderr, "zqd: can't make %s: %s\n", rec.dir, strerror(errno));
        return 1;
    }
    /* No SA_RESTART, so a signal ends a blocking read. SA_RESETHAND, so a second one kills. */
    struct sigaction sa = { .sa_handler = on_signal, .sa_flags = SA_RESETHAND };
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);       /* OpenSSL writing to a dead connection */
    if (run_for) {
        sigaction(SIGALRM, &sa, NULL);
        alarm(run_for);
    }

    static char json[1024];
    if (binance_symbol_json(z.symbol, json, sizeof json)) {
        fprintf(stderr, "zqd: couldn't get %s from Binance\n", z.symbol);
        return 1;
    }
    rec.json = json;
    if (reload(&z.past, now(CLOCK_REALTIME))) {
        fprintf(stderr, "zqd: out of memory for history\n");
        return 1;
    }

    z.epfd = epoll_create1(EPOLL_CLOEXEC);
    z.srv.name = z.name;
    z.srv.json = json;
    z.srv.snapshot = snapshot;
    z.srv.past = &z.past;
    z.srv.heard = 1;                            /* never */
    if (serve_open(&z.srv, z.epfd, addr, port)) {
        fprintf(stderr, "zqd: can't serve on %s port %s: %s\n", addr, port, strerror(errno));
        return 1;
    }
    fprintf(stderr, "zqd: serving %s on %s port %s\n", z.name, addr, port);

    z.last_report = z.last_check = z.last_flush = now(CLOCK_MONOTONIC);
    while (!stop) {
        int64_t t = now(CLOCK_MONOTONIC);
        if (!z.connected && t >= z.reconnect_at) feed_connect();
        serve_tick(&z.srv, t);
        report(t);

        struct epoll_event evs[64];
        int n = epoll_wait(z.epfd, evs, 64, spin ? 0 : 100);
        for (int i = 0; i < n; i++)             /* the market first, history can wait */
            if (evs[i].data.ptr == &feed_tag) on_feed();
        feed_check(t);                          /* after reading: we could've been the ones asleep */
        quiet_book(t);
        for (int i = 0; i < n && !stop; i++)
            if (evs[i].data.ptr != &feed_tag) serve_ready(&z.srv, evs[i].data.ptr, evs[i].events);
        serve_reap(&z.srv);
    }
    if (z.connected) binance_close(&z.b);
    serve_close(&z.srv);
    past_free(&z.past);
    rest_book_free(&z.rb);
    zq_close(&rec.f);
    free(z.snap);
    return failed;
}
