/* A client for testing zqd. Subscribes and checks everything it gets: no seq gaps, ids that
 * keep their price, a book that never crosses. At the end it subscribes a second time and
 * compares that fresh snapshot with the book it built from the stream. */
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "../src/book.h"
#include "../src/zq.h"

static volatile sig_atomic_t stop;
static void on_signal(int s) { stop = 1; }

static int64_t now(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

#define BUCKETS 100000
struct hist { uint64_t n[BUCKETS + 1], total; };
static void hist_add(struct hist *h, int64_t ns) {
    int64_t i = ns < 0 ? 0 : ns / 10;
    h->n[i > BUCKETS ? BUCKETS : i]++;
    h->total++;
}
static double pct(const struct hist *h, double p) {
    uint64_t want = (uint64_t)ceil(p * h->total), seen = 0;
    for (int i = 0; i <= BUCKETS; i++)
        if ((seen += h->n[i]) >= want && want) return (i * 10 + 5) / 1e3;
    return 0;
}

static int dial(const char *host, const char *port, const char *symbol, int history) {
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *res;
    if (getaddrinfo(host, port, &hints, &res)) return -1;
    int fd = -1;
    for (struct addrinfo *ai = res; ai && fd < 0; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd >= 0 && connect(fd, ai->ai_addr, ai->ai_addrlen)) { close(fd); fd = -1; }
    }
    freeaddrinfo(res);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    char sub[160], more[32] = "";
    if (history) snprintf(more, sizeof more, ", \"history\": %d", history);
    int n = snprintf(sub, sizeof sub, "{\"op\": \"sub\", \"symbols\": [\"%s\"]%s}\n", symbol, more);
    if (write(fd, sub, n) != n) { close(fd); return -1; }
    return fd;
}

/* A signal may only cut it short before the first byte, so a frame is never half read. */
static int read_full(int fd, void *p, size_t n, int interruptible) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, (char *)p + got, n - got);
        if (r < 0 && errno == EINTR && !(interruptible && !got)) continue;
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

struct frame { struct zq_frame h; char *p; size_t cap; int64_t arrived; };

static int next_frame(int fd, struct frame *f) {
    if (read_full(fd, &f->h, 32, 1)) return -1;
    size_t len = zq_payload(&f->h);
    if (f->h.version != ZQ_VERSION || len > 1u << 30) return -2;
    if (len > f->cap) {
        f->cap = len;
        if (!(f->p = realloc(f->p, len))) return -1;
    }
    if (read_full(fd, f->p, len, 0)) return -1;
    f->arrived = now();
    return 0;
}

/* The book a reader builds, plus what every id has meant so far. */
struct view {
    struct book book;
    double *price;
    int8_t *side;
    size_t ids;
    uint64_t bad_ids, crossed, batches;
};

static void view_reset(struct view *v) {
    book_clear(&v->book);
    memset(v->price, 0, v->ids * sizeof *v->price);
}

static int view_id(struct view *v, uint64_t id) {
    if (id < v->ids) return 0;
    size_t n = v->ids ? v->ids : 1 << 16;
    while (n <= id) n *= 2;
    v->price = realloc(v->price, n * sizeof *v->price);
    v->side = realloc(v->side, n);
    memset(v->price + v->ids, 0, (n - v->ids) * sizeof *v->price);
    v->ids = n;
    return 0;
}

static int crossed(const struct book *b) {
    double bid = -INFINITY, ask = INFINITY;
    for (int s = 0; s < 2; s++)
        for (size_t i = 0; i < b->side[s].cap; i++) {
            const struct level *l = &b->side[s].t[i];
            if (!l->id || !l->size) continue;
            if (s == ZQ_BID && l->price > bid) bid = l->price;
            if (s == ZQ_ASK && l->price < ask) ask = l->price;
        }
    return bid >= ask && bid != -INFINITY && ask != INFINITY;
}

static void apply(struct view *v, const struct zq_event *e, size_t n) {
    for (size_t i = 0; i < n; i++, e++) {
        int a = zq_action(e), s = zq_side(e);
        uint64_t id = zq_id(e), unused;
        if (a == ZQ_R) { view_reset(v); continue; }
        if (a == ZQ_A || a == ZQ_M || a == ZQ_C) {
            view_id(v, id);
            if (a == ZQ_A && v->price[id] && (v->price[id] != e->price || v->side[id] != s)) v->bad_ids++;
            if (a != ZQ_A && (v->price[id] != e->price || v->side[id] != s)) v->bad_ids++;
            v->price[id] = e->price;
            v->side[id] = (int8_t)s;
            book_set(&v->book, s, e->price, a == ZQ_C ? 0 : e->size, &unused);
        }
        if (!(zq_flags(e) & ZQ_MORE) && a != ZQ_T && ++v->batches % 20 == 0 && crossed(&v->book)) v->crossed++;
    }
}

/* Same levels, same sizes, and every id in the snapshot means what the stream said it means. */
static int same_book(struct view *v, const struct zq_event *e, size_t n) {
    struct book fresh = { 0 };
    book_clear(&fresh);
    uint64_t unused, wrong_id = 0, levels = 0, mismatched = 0;
    for (size_t i = 0; i < n; i++) {
        if (zq_action(&e[i]) != ZQ_A) continue;
        book_set(&fresh, zq_side(&e[i]), e[i].price, e[i].size, &unused);
        uint64_t id = zq_id(&e[i]);
        if (id >= v->ids || v->price[id] != e[i].price) wrong_id++;
    }
    for (int s = 0; s < 2; s++)
        for (int pass = 0; pass < 2; pass++) {
            const struct book *a = pass ? &fresh : &v->book, *b = pass ? &v->book : &fresh;
            for (size_t i = 0; i < a->side[s].cap; i++) {
                const struct level *l = &a->side[s].t[i];
                if (!l->id || !l->size) continue;
                const struct level *o = book_find(b, s, l->price);
                levels += !pass;
                if (!o || o->size != l->size) mismatched++;
            }
        }
    printf("zqtail: fresh snapshot vs the book from the stream: %llu levels, %llu mismatched, %llu ids wrong\n",
           (unsigned long long)levels, (unsigned long long)mismatched, (unsigned long long)wrong_id);
    book_free(&fresh);
    return !mismatched && !wrong_id && levels;
}

int main(int argc, char **argv) {
    const char *host = "127.0.0.1", *port = ZQ_PORT, *out = NULL;
    int seconds = 0, history = 0, quiet = 0, opt;
    while ((opt = getopt(argc, argv, "h:p:H:t:w:q")) != -1) {
        switch (opt) {
        case 'h': host = optarg; break;
        case 'p': port = optarg; break;
        case 'H': history = atoi(optarg); break;
        case 't': seconds = atoi(optarg); break;
        case 'w': out = optarg; break;
        case 'q': quiet = 1; break;
        default:
            fprintf(stderr, "usage: zqtail [-h host] [-p port] [-H history seconds] [-t seconds] [-w file.zq] [-q] [binance:BTCUSDT]\n");
            return 2;
        }
    }
    const char *symbol = optind < argc ? argv[optind] : "binance:BTCUSDT";
    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGALRM, &sa, NULL);
    if (seconds) alarm(seconds);

    int64_t first_ts = 0, last_ts = 0;
    int fd = dial(host, port, symbol, history);
    if (fd < 0) { fprintf(stderr, "zqtail: can't connect to %s port %s\n", host, port); return 1; }

    static struct hist relay, wire;
    static struct view v;
    struct frame f = { 0 };
    struct zq_file file = { 0 };
    uint64_t frames = 0, events = 0, old = 0, beats = 0, gaps = 0, last = 0, errors = 0;
    int synced = 0;
    int64_t last_print = now();

    while (!stop) {
        int r = next_frame(fd, &f);
        if (r && stop) break;           /* the timer cut a read short: on to the final check */
        if (r) {
            fprintf(stderr, "zqtail: %s\n", r == -2 ? "bad frame" : "connection closed");
            return 1;
        }
        frames++;
        switch (f.h.type) {
        case ZQ_SYMBOL:
            if (!quiet) printf("zqtail: %.*s\n", (int)f.h.count, f.p);
            if (out && !file.f) {
                char *json = strndup(f.p, f.h.count);
                if (zq_create(&file, out, json)) { fprintf(stderr, "zqtail: can't create %s\n", out); return 1; }
                free(json);
            }
            break;
        case ZQ_HEARTBEAT: beats++; break;
        case ZQ_ERROR: fprintf(stderr, "zqtail: relay says: %.*s\n", (int)f.h.count, f.p); errors++; break;
        case ZQ_HISTORY: {                              /* a full book, then what happened since, then live */
            const struct zq_event *e = (const struct zq_event *)f.p;
            if (events > old || !history || f.h.ts_recv || (!old && zq_action(e) != ZQ_R)) errors++;
            if (!old) first_ts = e->ts;
            synced = 1;
            last = f.h.seq;
            old += f.h.count;
            events += f.h.count;
            last_ts = e[f.h.count - 1].ts;
            apply(&v, e, f.h.count);
            if (file.f) zq_write(&file, e, f.h.count);
            break;
        }
        case ZQ_EVENTS: {
            const struct zq_event *e = (const struct zq_event *)f.p;
            if (!synced) {
                if (zq_action(e) != ZQ_R) break;        /* waiting for the first snapshot */
                synced = 1;
            } else if (f.h.seq != last + 1) {
                gaps++;
            }
            last = f.h.seq;
            events += f.h.count;
            if (f.h.ts_recv && !(zq_flags(e) & ZQ_SNAPSHOT)) {     /* live frames, not snapshots */
                hist_add(&relay, f.h.ts_send - f.h.ts_recv);
                hist_add(&wire, f.arrived - f.h.ts_send);
            }
            apply(&v, e, f.h.count);
            if (file.f) zq_write(&file, e, f.h.count);
            break;
        }
        default: fprintf(stderr, "zqtail: unknown frame type %d\n", f.h.type); errors++;
        }
        if (!quiet && f.arrived - last_print >= 10000000000LL) {
            last_print = f.arrived;
            printf("zqtail: %llu frames, %llu events, seq %llu | relay %.2f µs p50, %.2f µs p99 | "
                   "wire %.2f µs p50, %.2f µs p99\n",
                   (unsigned long long)frames, (unsigned long long)events, (unsigned long long)last,
                   pct(&relay, .5), pct(&relay, .99), pct(&wire, .5), pct(&wire, .99));
        }
    }

    /* A second subscription gets a snapshot at the relay's current seq. Catch the stream up
     * to exactly that seq, then both should be the same book. */
    int ok = synced;
    int fd2 = synced ? dial(host, port, symbol, 0) : -1;
    struct frame g = { 0 };
    stop = 0;
    alarm(10);
    while (fd2 >= 0 && !next_frame(fd2, &g) && g.h.type != ZQ_EVENTS) {}
    if (fd2 >= 0 && g.h.type == ZQ_EVENTS) {
        while (last < g.h.seq && !next_frame(fd, &f))
            if (f.h.type == ZQ_EVENTS) {
                if (f.h.seq != last + 1) gaps++;
                last = f.h.seq;
                apply(&v, (const struct zq_event *)f.p, f.h.count);
            }
        ok = last == g.h.seq && same_book(&v, (const struct zq_event *)g.p, g.h.count);
    } else {
        ok = 0;
        fprintf(stderr, "zqtail: couldn't get a second snapshot\n");
    }

    if (history) {
        printf("zqtail: history: %.0f s, %llu events, %.1f MB\n", (double)(last_ts - first_ts) / 1e9,
               (unsigned long long)old, (double)old * 32 / 1e6);
        if (!old) ok = 0;
    }
    printf("zqtail: %llu frames, %llu events, %llu heartbeats | seq gaps %llu, ids broken %llu, crossed %llu (sampled), "
           "errors %llu\n",
           (unsigned long long)frames, (unsigned long long)events, (unsigned long long)beats, (unsigned long long)gaps,
           (unsigned long long)v.bad_ids, (unsigned long long)v.crossed, (unsigned long long)errors);
    printf("zqtail: relay %.2f µs p50, %.2f µs p99 | wire %.2f µs p50, %.2f µs p99 (%llu live frames)\n", pct(&relay, .5),
           pct(&relay, .99), pct(&wire, .5), pct(&wire, .99), (unsigned long long)relay.total);
    if (file.f) zq_close(&file);
    ok = ok && !gaps && !v.bad_ids && !v.crossed && !errors;
    puts(ok ? "zqtail: ok" : "zqtail: FAIL");
    return !ok;
}
