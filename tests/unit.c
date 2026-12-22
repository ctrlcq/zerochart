/* Offline tests: no network, runs in a second. `make test` */
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../src/binance.h"
#include "../src/serve.h"

static int fails;
#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            fprintf(stderr, "  %s:%d: %s\n", __FILE__, __LINE__, #c);     \
            fails++;                                                      \
        }                                                                 \
    } while (0)

/* Must give exactly what strtod gives, or prices drift by a hair and stop matching. */
static void test_decimal(void) {
    srand(7);
    char s[64];
    int wrong = 0;
    for (int i = 0; i < 1000000 && wrong < 5; i++) {
        int k = 0, whole = rand() % 13, frac = rand() % 9;
        s[k++] = (char)('0' + rand() % 10);
        for (int j = 1; j < whole; j++) s[k++] = (char)('0' + rand() % 10);
        if (frac) {
            s[k++] = '.';
            for (int j = 0; j < frac; j++) s[k++] = (char)('0' + rand() % 10);
        }
        s[k] = '"';
        s[k + 1] = 0;
        const char *end;
        double a = parse_decimal(s, &end), b = strtod(s, NULL);
        if (a != b || end != s + k) {
            fprintf(stderr, "  decimal %s: %.17g, strtod %.17g\n", s, a, b);
            wrong++;
        }
    }
    CHECK(!wrong);
    const char *end, *big = "123456789012345678901.5\"";      /* too long: falls back to strtod */
    CHECK(parse_decimal(big, &end) == strtod(big, NULL) && *end == '"');
    CHECK(parse_decimal("0.00000000\"", &end) == 0);
    CHECK(parse_decimal("46384.93000000\"", &end) == 46384.93);
}

/* Random sizes, a third of them 0, at prices in a window that moves from 0 to `prices` (what it
 * leaves behind goes), on a table that starts `cap` big (0: the usual). How many things are wrong. */
static int churn(struct book *b, size_t cap, int prices, int wide, int steps) {
    struct side_map *m = &b->side[ZQ_BID];
    double *want_size = calloc((size_t)prices, sizeof *want_size);
    long live = 0;
    int bad = 0;
    uint64_t id;
    book_free(b);
    book_clear(b);
    if (cap) *m = (struct side_map){ calloc(cap, sizeof *m->t), cap, 0 };
    if (!want_size || (cap && !m->t)) return 1;
    for (int step = 0; step < steps; step++) {
        int lo = (int)((int64_t)step * (prices - wide) / steps), i = lo + rand() % wide;
        if (lo && want_size[lo - 1] != 0) i = lo - 1;
        double size = i < lo || rand() % 3 == 0 ? 0 : (rand() % 100 + 1) * 0.5, was = want_size[i];
        int want = was == size ? -1 : size == 0 ? ZQ_C : was == 0 ? ZQ_A : ZQ_M;
        bad += book_set(b, ZQ_BID, i * 0.01, size, &id) != want;
        live += (want == ZQ_A) - (want == ZQ_C);
        want_size[i] = size;
    }
    for (int i = 0; i < prices; i++) {
        const struct level *l = book_find(b, ZQ_BID, i * 0.01);
        bad += want_size[i] != 0 ? !l || l->size != want_size[i] : l != NULL;
    }
    bad += m->used != (size_t)live;
    free(want_size);
    return bad;
}

static void test_book(void) {
    struct book b = { 0 };
    book_clear(&b);
    uint64_t id, id2;
    CHECK(book_set(&b, ZQ_BID, 100.5, 2, &id) == ZQ_A);
    CHECK(book_set(&b, ZQ_BID, 100.5, 2, &id2) == -1);                   /* same size: nothing */
    CHECK(book_set(&b, ZQ_BID, 100.5, 3, &id2) == ZQ_M && id2 == id);
    CHECK(book_set(&b, ZQ_BID, 100.5, 0, &id2) == ZQ_C && id2 == id);
    CHECK(book_set(&b, ZQ_BID, 100.5, 0, &id2) == -1);                   /* already gone */
    CHECK(b.side[ZQ_BID].used == 0);                                    /* gone is gone */
    CHECK(book_set(&b, ZQ_BID, 100.5, 1, &id2) == ZQ_A && id2 != id);    /* back, new id */
    CHECK(book_set(&b, ZQ_ASK, 100.5, 1, &id) == ZQ_A && id != id2);     /* other side, own id */
    CHECK(book_set(&b, ZQ_ASK, 101, 0, &id2) == -1);                     /* removing what isn't there */

    /* enough levels to make the table grow a few times */
    book_clear(&b);
    int bad = 0;
    for (int i = 0; i < 600000; i++) bad += book_set(&b, ZQ_BID, i * 0.01, i + 1, &id) != ZQ_A;
    for (int i = 0; i < 600000; i++) {
        const struct level *l = book_find(&b, ZQ_BID, i * 0.01);
        bad += !l || l->size != i + 1 || l->id != (uint64_t)i + 1;
    }
    CHECK(!bad);
    CHECK(!book_find(&b, ZQ_ASK, 0.01));

    /* A tiny table: levels pile up next to each other and wrap around its end, which is where
     * taking one out can lose the others. */
    srand(3);
    CHECK(!churn(&b, 64, 200, 100, 200000));
    /* A price that drifts all day: a million prices, a few thousand at a time. The table only
     * holds what's there now, so it never grows. */
    CHECK(!churn(&b, 0, 1000000, 4000, 2000000));
    CHECK(b.side[ZQ_BID].cap == 1 << 17);
    book_free(&b);
}

static struct zq_event ev(int i, int flags) {
    return zq_ev(1700000000000000000LL + i, i % 3 ? ZQ_A : ZQ_T, i % 2, 100 + i, i, (uint64_t)i << 40, flags);
}

static void test_file(void) {
    mkdir("tests/out", 0755);
    const char *path = "tests/out/unit.zq";
    unlink(path);
    struct zq_file f, again;
    CHECK(!zq_create(&f, path, "{\"symbol\":\"X\"}"));
    CHECK(zq_create(&again, path, "{}") && errno == EEXIST);       /* never overwrites */
    zq_close(&f);
    unlink(path);

    CHECK(!zq_create(&f, path, "{\"symbol\":\"X\"}"));
    struct zq_event all[1000];
    for (int i = 0; i < 1000; i++) all[i] = ev(i, i % 10 == 9 ? 0 : ZQ_MORE);
    zq_write(&f, all, 1000);
    zq_close(&f);

    struct zq_data d;
    CHECK(!zq_load(&d, path));
    CHECK(d.count == 1000 && !d.truncated);
    CHECK(d.json_len == 14 && !memcmp(d.json, "{\"symbol\":\"X\"}", 14));
    CHECK(!memcmp(d.events, all, sizeof all));
    CHECK(zq_id(&d.events[999]) == 999ull << 40);
    zq_unload(&d);

    /* a crash: events on disk, header never finished, cut in the middle of a batch */
    unlink(path);
    CHECK(!zq_create(&f, path, "{}"));
    zq_write(&f, all, 1000);
    struct zq_event half[5];
    for (int i = 0; i < 5; i++) half[i] = ev(i, ZQ_MORE);
    zq_write(&f, half, 5);
    fclose(f.f);
    CHECK(!zq_load(&d, path));
    CHECK(d.truncated && d.count == 1000);
    zq_unload(&d);

    FILE *junk = fopen(path, "wb");
    fwrite("NOPE0000000000000000000000000000", 1, 32, junk);
    fclose(junk);
    CHECK(zq_load(&d, path));
    unlink(path);
}

static void handle(struct binance *b, const char *m) { CHECK(binance_handle(b, m, strlen(m)) == 0); }

static void test_binance(void) {
    struct binance b;
    memset(&b, 0, sizeof b);
    b.ws.fd = -1;
    book_clear(&b.book);
    b.state = LIVE;
    b.last_u = 100;

    handle(&b, "{\"stream\":\"btcusdt@depth@100ms\",\"data\":{\"e\":\"depthUpdate\",\"E\":1700000000000,"
               "\"s\":\"BTCUSDT\",\"U\":101,\"u\":103,\"b\":[[\"100.00\",\"1.5\"],[\"99.99\",\"0.00\"]],"
               "\"a\":[[\"100.01\",\"2\"]]}}");
    CHECK(b.kind == MSG_DEPTH && b.last_u == 103);
    CHECK(b.nev == 2);                                     /* 99.99 at 0 wasn't there: no event */
    CHECK(zq_action(&b.ev[0]) == ZQ_A && zq_side(&b.ev[0]) == ZQ_BID && b.ev[0].price == 100 && b.ev[0].size == 1.5);
    CHECK(zq_flags(&b.ev[0]) == ZQ_MORE);
    CHECK(zq_action(&b.ev[1]) == ZQ_A && zq_side(&b.ev[1]) == ZQ_ASK && zq_flags(&b.ev[1]) == 0);
    CHECK(b.ev[0].ts == 1700000000000000000LL);
    uint64_t bid_id = zq_id(&b.ev[0]);

    handle(&b, "{\"stream\":\"x\",\"data\":{\"e\":\"depthUpdate\",\"E\":1,\"U\":90,\"u\":100,\"b\":[[\"5\",\"5\"]],\"a\":[]}}");
    CHECK(b.nev == 0 && b.dropped == 1 && b.last_u == 103);            /* older than the book */

    handle(&b, "{\"stream\":\"x\",\"data\":{\"e\":\"depthUpdate\",\"E\":1700000000100,\"U\":104,\"u\":104,"
               "\"b\":[[\"100.00\",\"0.00000000\"]],\"a\":[]}}");
    CHECK(b.nev == 1 && zq_action(&b.ev[0]) == ZQ_C && zq_id(&b.ev[0]) == bid_id && zq_flags(&b.ev[0]) == 0);

    handle(&b, "{\"stream\":\"btcusdt@trade\",\"data\":{\"e\":\"trade\",\"E\":1700000000500,\"s\":\"BTCUSDT\","
               "\"t\":1,\"p\":\"100.01\",\"q\":\"0.5\",\"T\":1700000000499,\"m\":true,\"M\":true}}");
    CHECK(b.kind == MSG_TRADE && b.nev == 1);
    CHECK(zq_action(&b.ev[0]) == ZQ_T && zq_side(&b.ev[0]) == ZQ_ASK);  /* buyer was maker: a seller hit */
    CHECK(b.ev[0].price == 100.01 && b.ev[0].size == 0.5 && zq_id(&b.ev[0]) == 0);
    CHECK(b.ev[0].ts == 1700000000499000000 && b.exch_ts == 1700000000500000000);     /* traded at T, sent at E */

    handle(&b, "{\"stream\":\"btcusdt@trade\",\"data\":{\"e\":\"trade\",\"E\":1700000000600,\"p\":\"100.02\","
               "\"q\":\"1\",\"T\":1700000000600,\"m\":false}}");
    CHECK(zq_side(&b.ev[0]) == ZQ_BID);

    handle(&b, "{\"result\":null,\"id\":1}");                          /* not market data */
    CHECK(b.kind == MSG_NONE && b.nev == 0);

    b.nev = 0;
    CHECK(binance_snapshot_events(&b, 42) == 2);                       /* R + the one ask left */
    CHECK(zq_action(&b.ev[0]) == ZQ_R && isnan(b.ev[0].price) && zq_flags(&b.ev[0]) == (ZQ_SNAPSHOT | ZQ_MORE));
    CHECK(zq_action(&b.ev[1]) == ZQ_A && b.ev[1].price == 100.01 && zq_flags(&b.ev[1]) == ZQ_SNAPSHOT);
    binance_close(&b);
}

/* A made up market: a relay serving it, and clients that read slowly while it goes on. Every
 * client has to end up with exactly the events that were sent, wherever its history began. */
#define LEVELS 3000
static struct {
    struct book book;
    struct server s;
    struct past past;
    struct zq_event *all, *snap;            /* everything sent, in order */
    size_t n, cap, snap_len, snap_cap;
    int64_t ts;
} m;

struct reader {
    int fd, history, bad, live;
    char *buf;
    size_t len, done;                       /* bytes received, bytes checked */
    struct zq_event *got;
    size_t n, cap;
    uint64_t seq;
};

static size_t market_book(void *ctx, const struct zq_event **ev) {
    m.snap_len = 0;
    size_t n = book_events(&m.book, m.ts, &m.snap, &m.snap_len, &m.snap_cap);
    *ev = m.snap;
    return n;
}

static void market_send(const struct zq_event *ev, size_t n) {
    if (m.n + n > m.cap) m.all = realloc(m.all, (m.cap = (m.n + n) * 2) * sizeof *m.all);
    memcpy(m.all + m.n, ev, n * sizeof *ev);
    m.n += n;
    serve_events(&m.s, ev, n, 1);
    CHECK(!past_add(&m.past, ev, n));
}

static void market_step(void) {             /* one message, a second later */
    struct zq_event ev[8];
    size_t n = 0, want = 1 + (size_t)rand() % 8;
    m.ts += 1000000000;
    while (n < want) {
        int side = rand() % 2, at = 1 + rand() % LEVELS;
        uint64_t id;
        double size = rand() % 4 ? 1 + rand() % 50 : 0;
        int a = book_set(&m.book, side, side ? 10000 + at : 10000 - at, size, &id);
        if (a >= 0) ev[n++] = zq_ev(m.ts, a, side, side ? 10000 + at : 10000 - at, size, id, ZQ_MORE);
    }
    ev[n - 1].bits &= ~ZQ_MORE;
    market_send(ev, n);
    if (!past_due(&m.past, m.ts)) return;
    const struct zq_event *b;
    size_t k = market_book(NULL, &b);
    CHECK(!past_cut(&m.past, b, k));
}

static void market_serve(void) {
    struct epoll_event ev[16];
    int n = epoll_wait(m.s.epfd, ev, 16, 0);
    for (int i = 0; i < n; i++) serve_ready(&m.s, ev[i].data.ptr, ev[i].events);
    serve_reap(&m.s);
}

static struct reader reader_open(int port, int history) {
    struct reader r = { .fd = socket(AF_INET, SOCK_STREAM, 0), .history = history, .buf = malloc(1 << 26) };
    int small = 4096;                       /* so the relay runs into a full socket all the time */
    setsockopt(r.fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof small);
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = (in_port_t)port, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    CHECK(!connect(r.fd, (struct sockaddr *)&to, sizeof to));
    market_serve();                         /* takes the connection */
    setsockopt(m.s.c[m.s.n - 1]->fd, SOL_SOCKET, SO_SNDBUF, &small, sizeof small);
    char sub[128];
    int n = snprintf(sub, sizeof sub, history ? "{\"op\": \"sub\", \"symbols\": [\"x:Y\"], \"history\": %d}\n"
                                              : "{\"op\": \"sub\", \"symbols\": [\"x:Y\"]}\n", history);
    CHECK(write(r.fd, sub, (size_t)n) == n);
    return r;
}

static void reader_read(struct reader *r) {
    ssize_t k = recv(r->fd, r->buf + r->len, 1 + (size_t)rand() % 60000, MSG_DONTWAIT);
    if (k > 0) r->len += (size_t)k;
    while (r->len - r->done >= 32) {
        struct zq_frame f;
        memcpy(&f, r->buf + r->done, 32);
        size_t need = 32 + zq_payload(&f);
        if (r->len - r->done < need) return;
        if (f.type == ZQ_HISTORY || f.type == ZQ_EVENTS) {
            if (f.type == ZQ_HISTORY) r->bad += r->live || !r->history || f.ts_recv;
            else r->bad += (r->live || r->history) && f.seq != r->seq + 1, r->live = 1;
            r->seq = f.seq;
            if (r->n + f.count > r->cap)
                r->got = realloc(r->got, (r->cap = (r->n + f.count) * 2) * sizeof *r->got);
            memcpy(r->got + r->n, r->buf + r->done + 32, f.count * sizeof *r->got);
            r->n += f.count;
        } else {
            r->bad += f.type != ZQ_SYMBOL && f.type != ZQ_HEARTBEAT;
        }
        r->done += need;
    }
}

/* It started with a full book. After it, was it everything from there to the end? */
static int complete(const struct reader *r) {
    size_t book = 0;
    while (book < r->n && zq_flags(&r->got[book]) & ZQ_SNAPSHOT) book++;
    size_t rest = r->n - book;
    return book && zq_action(r->got) == ZQ_R && rest <= m.n && !r->bad &&
           !memcmp(r->got + book, m.all + m.n - rest, rest * sizeof *m.all);
}

static void test_history(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    m.ts = ((int64_t)t.tv_sec - 4000) * 1000000000;     /* the first 3700 steps are the past */
    m.past.keep = 1200000000000;
    m.s = (struct server){ .name = "x:Y", .json = "{}", .snapshot = market_book, .past = &m.past };
    CHECK(!serve_open(&m.s, epoll_create1(0), "127.0.0.1", "0"));
    struct sockaddr_in at;
    socklen_t al = sizeof at;
    getsockname(m.s.listen_fd, (struct sockaddr *)&at, &al);

    book_clear(&m.book);
    uint64_t id;
    for (int i = 1; i <= LEVELS; i++) book_set(&m.book, ZQ_BID, 10000 - i, i, &id), book_set(&m.book, ZQ_ASK, 10000 + i, i, &id);
    const struct zq_event *b;
    size_t k = market_book(NULL, &b);
    market_send(b, k);
    for (int i = 0; i < 3700; i++) market_step();

    int pieces = 0;
    for (struct seg *g = m.past.oldest; g; g = g->next) pieces++;
    CHECK(pieces == 13 || pieces == 14);                    /* 1200 s in pieces of 100, and the one going */

    struct reader r[4] = { reader_open(at.sin_port, 0), reader_open(at.sin_port, 1000000), reader_open(at.sin_port, 700),
                           reader_open(at.sin_port, 350) };
    for (int i = 0; i < 20000; i++) {
        if (i < 6000 && i % 5 == 0) market_step();          /* goes on while they're still getting history */
        if (i == 3000) {                                    /* Binance lost and back: a new book, its own R */
            k = market_book(NULL, &b);
            market_send(b, k);
        }
        market_serve();
        for (int c = 0; c < 4; c++) if (rand() % 4 == 0) reader_read(&r[c]);
    }
    for (int c = 0; c < 4; c++) {
        CHECK(!r[c].bad && r[c].seq == m.s.seq);
        CHECK(complete(&r[c]));
    }
    CHECK(r[1].n > r[2].n && r[2].n > r[3].n && r[3].n > r[0].n);
    CHECK(serve_subscribers(&m.s) == 4 && !m.s.too_slow);

    /* one so slow that what it's reading is long past an hour old: it can't be freed yet */
    struct reader slow = reader_open(at.sin_port, 1000000);
    for (int i = 0; i < 20; i++) market_serve(), reader_read(&slow);
    CHECK(slow.n && !slow.live);
    for (int i = 0; i < 3000; i++) market_step(), market_serve();
    for (int i = 0; i < 20000; i++) market_serve(), reader_read(&slow);
    CHECK(slow.seq == m.s.seq && complete(&slow));
    close(slow.fd);
    free(slow.buf);
    free(slow.got);

    /* one that leaves in the middle of it: nothing may stay pinned */
    struct reader gone = reader_open(at.sin_port, 1000000);
    for (int i = 0; i < 50; i++) market_serve(), reader_read(&gone);
    close(gone.fd);
    for (int i = 0; i < 50; i++) market_serve();
    int readers = 0;
    for (struct seg *g = m.past.oldest; g; g = g->next) readers += g->readers;
    CHECK(!readers);

    for (int c = 0; c < 4; c++) close(r[c].fd), free(r[c].buf), free(r[c].got);
    free(gone.buf);
    free(gone.got);
    int ep = m.s.epfd;
    serve_close(&m.s);
    close(ep);
    past_free(&m.past);
    book_free(&m.book);
    free(m.all);
    free(m.snap);
}

/* The book after every event of a list, as text: what a client would have at the end of it. */
static double book_sum(const struct zq_event *ev, size_t n, struct book *b) {
    double sum = 0;
    for (size_t i = 0; i < n; i++) {
        if (zq_action(&ev[i]) == ZQ_R) book_clear(b);
        if (zq_action(&ev[i]) <= ZQ_M)
            book_put(b, zq_side(&ev[i]), ev[i].price, zq_action(&ev[i]) == ZQ_C ? 0 : ev[i].size, zq_id(&ev[i]));
    }
    for (int s = 0; s < 2; s++)
        for (size_t i = 0; i < b->side[s].cap; i++)
            sum += b->side[s].t[i].size * (b->side[s].t[i].price + (double)b->side[s].t[i].id * 7 + s);
    return sum;
}

/* History that came from m.all: is it everything since `from`, in pieces that start with the right
 * book, and one that starts with the reset? */
static void check_pieces(const struct past *p, int64_t from, size_t reset) {
    size_t at = 0, bad = 0, pieces = 0, resets = 0;
    struct book ours = { 0 }, theirs = { 0 };
    for (struct seg *g = p->oldest; g; g = g->next, pieces++) {
        const struct zq_event *e = g->ev + g->skip;             /* what's in it, without the book we put there */
        size_t n = g->n - g->skip;
        if (g == p->oldest) {
            CHECK(g->skip && n && g->ev[0].ts >= from && g->ev[0].ts <= from + 1000000000);
            while (at < m.n && memcmp(m.all + at, e, sizeof *e)) at++;
        }
        if (g->skip) bad += book_sum(g->ev, g->skip, &ours) != book_sum(m.all, at, &theirs);
        else resets += at == reset;
        bad += at + n > m.n || memcmp(m.all + at, e, n * sizeof *e);
        at += n;
    }
    CHECK(!bad && at == m.n && resets == 1);
    CHECK(pieces >= 10 && pieces <= 13);
    book_free(&ours);
    book_free(&theirs);
}

static void test_reload(void) {
    memset(&m, 0, sizeof m);
    m.ts = 1000000000000;
    m.s = (struct server){ .name = "x:Y", .json = "{}" };       /* nobody's connected */
    book_clear(&m.book);
    const struct zq_event *b;
    uint64_t id;
    for (int i = 1; i <= LEVELS; i++) book_set(&m.book, ZQ_BID, 10000 - i, i, &id), book_set(&m.book, ZQ_ASK, 10000 + i, i, &id);
    size_t n = market_book(NULL, &b);           /* first: it sets b */
    market_send(b, n);
    size_t reset = 0;
    for (int i = 0; i < 3000; i++) {
        if (i == 2500) {                                        /* it was off for a while */
            m.ts += 300000000000;
            reset = m.n;
            size_t k = market_book(NULL, &b);
            market_send(b, k);
        }
        market_step();
    }
    int64_t last = m.all[m.n - 1].ts, from = last - 1200000000000;
    struct past p = { .keep = 1200000000000 };
    CHECK(!past_load(&p, m.all, m.n, from, INT64_MAX));
    check_pieces(&p, from, reset);
    past_free(&p);

    struct past two = { .keep = 1200000000000 };                /* two files, the first one only up to the second */
    CHECK(!past_load(&two, m.all, m.n, from, m.all[reset].ts));
    CHECK(!past_load(&two, m.all + reset, m.n - reset, from, INT64_MAX));
    check_pieces(&two, from, reset);
    past_free(&two);
    struct past off = { 0 };
    CHECK(!past_load(&off, m.all, m.n, from, INT64_MAX) && !off.oldest);
    past_free(&m.past);
    book_free(&m.book);
    free(m.all);
    free(m.snap);
}

int main(void) {
    struct { const char *name; void (*fn)(void); } tests[] = {
        { "decimal", test_decimal }, { "book", test_book },       { "file", test_file },
        { "binance", test_binance }, { "history", test_history }, { "reload", test_reload },
    };
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        int before = fails;
        tests[i].fn();
        printf("%-8s %s\n", tests[i].name, fails == before ? "ok" : "FAIL");
    }
    return fails != 0;
}
