#define _GNU_SOURCE
#include "binance.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef REST_HOST               /* tests/faults.py has a Binance of its own */
#define REST_HOST "data-api.binance.vision"
#define WS_HOST "data-stream.binance.vision"
#endif

/* Exact powers of ten: m / P10[k] rounds the same as strtod when m < 2^53 and k <= 22. */
static const double P10[23] = { 1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                                1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22 };

double parse_decimal(const char *p, const char **end) {
    const char *s = p;
    uint64_t m = 0;
    int digits = 0, frac = -1;
    for (;; p++) {
        if (*p >= '0' && *p <= '9') {
            if (++digits > 19) return strtod(s, (char **)end);
            m = m * 10 + (uint64_t)(*p - '0');
            if (frac >= 0) frac++;
        } else if (*p == '.' && frac < 0) {
            frac = 0;
        } else {
            break;
        }
    }
    if (frac < 0) frac = 0;
    if (m >= 1ull << 53 || frac > 22) return strtod(s, (char **)end);
    *end = p;
    return (double)m / P10[frac];
}

static const char *find(const char *p, const char *end, const char *key) {
    const char *k = p < end ? memmem(p, end - p, key, strlen(key)) : NULL;
    return k ? k + strlen(key) : NULL;
}

static int num(const char *p, const char *end, const char *key, uint64_t *v) {
    p = find(p, end, key);
    if (!p) return -1;
    *v = strtoull(p, NULL, 10);
    return 0;
}

static int push(struct binance *b, struct zq_event e) {
    if (b->nev == b->ev_cap) {
        size_t cap = b->ev_cap ? b->ev_cap * 2 : 1 << 14;
        struct zq_event *n = realloc(b->ev, cap * sizeof *n);
        if (!n) return -1;
        b->ev = n;
        b->ev_cap = cap;
    }
    b->ev[b->nev++] = e;
    return 0;
}

static void touch(struct binance *b, int side, double price) {
    if (b->ntouched[side] == b->touched_cap) {
        size_t cap = b->touched_cap ? b->touched_cap * 2 : 1024;
        for (int s = 0; s < 2; s++) {
            double *t = realloc(b->touched[s], cap * sizeof *t);
            if (!t) return;
            b->touched[s] = t;
        }
        b->touched_cap = cap;
    }
    b->touched[side][b->ntouched[side]++] = price;
}

/* [["price","size"],...]. f is called for every level. */
typedef int (*level_fn)(void *ctx, int side, double price, double size);
static const char *levels(const char *p, const char *end, int side, level_fn f, void *ctx) {
    if (!p || p >= end || *p != '[') return NULL;
    for (p++; p < end;) {
        if (*p == ',') p++;
        if (*p == ']') return p + 1;
        if (p + 2 >= end || p[0] != '[' || p[1] != '"') return NULL;
        double price = parse_decimal(p + 2, &p);
        if (p + 2 >= end || p[0] != '"' || p[1] != ',' || p[2] != '"') return NULL;
        double size = parse_decimal(p + 3, &p);
        if (p + 1 >= end || p[0] != '"' || p[1] != ']') return NULL;
        p += 2;
        if (f(ctx, side, price, size)) return NULL;
    }
    return NULL;
}

static int rest_add(void *ctx, int side, double price, double size) {
    struct rest_book *rb = ctx;
    if (!(rb->n[side] & (rb->n[side] + 1)) || !rb->px[side]) {        /* at 0, 1, 3, 7, ...: grow */
        size_t cap = (rb->n[side] + 1) * 2;
        double *px = realloc(rb->px[side], cap * sizeof *px), *sz = px ? realloc(rb->sz[side], cap * sizeof *sz) : NULL;
        if (px) rb->px[side] = px;
        if (!sz) return -1;
        rb->sz[side] = sz;
    }
    rb->px[side][rb->n[side]] = price;
    rb->sz[side][rb->n[side]++] = size;
    return 0;
}

int binance_rest_book(const char *symbol, struct rest_book *rb) {
    memset(rb, 0, sizeof *rb);
    char path[128];
    snprintf(path, sizeof path, "/api/v3/depth?symbol=%s&limit=5000", symbol);
    size_t n;
    char *body = https_get(REST_HOST, path, &n);
    if (!body) return -1;
    const char *end = body + n;
    int ok = !num(body, end, "\"lastUpdateId\":", &rb->last_id) &&
             levels(find(body, end, "\"bids\":"), end, ZQ_BID, rest_add, rb) &&
             levels(find(body, end, "\"asks\":"), end, ZQ_ASK, rest_add, rb);
    free(body);
    if (!ok) rest_book_free(rb);
    return ok ? 0 : -1;
}

void rest_book_free(struct rest_book *rb) {
    for (int s = 0; s < 2; s++) { free(rb->px[s]); free(rb->sz[s]); }
    memset(rb, 0, sizeof *rb);
}

/* 1: it's older than first_U, or empty. */
static int try_snapshot(struct binance *b, uint64_t first_U) {
    struct rest_book rb;
    if (binance_rest_book(b->symbol, &rb)) return -1;
    if (rb.last_id < first_U || !rb.n[ZQ_BID] || !rb.n[ZQ_ASK]) {
        rest_book_free(&rb);
        return 1;
    }
    book_clear(&b->book);
    uint64_t id;
    for (int s = 0; s < 2; s++)
        for (size_t i = 0; i < rb.n[s]; i++) book_set(&b->book, s, rb.px[s][i], rb.sz[s][i], &id);
    b->last_u = rb.last_id;
    b->floor_bid = rb.px[ZQ_BID][rb.n[ZQ_BID] - 1];
    b->ceil_ask = rb.px[ZQ_ASK][rb.n[ZQ_ASK] - 1];
    b->state = SNAPSHOT_PENDING;
    rest_book_free(&rb);
    return 0;
}

/* Binance's way: a snapshot that isn't older than the first diff we hold. */
static int load_snapshot(struct binance *b, uint64_t first_U) {
    for (int tries = 0, r; tries < 10; tries++) {
        if (tries) nanosleep(&(struct timespec){ 0, 300000000 }, NULL);
        if ((r = try_snapshot(b, first_U)) <= 0) return r;      /* asking on and on gets us banned */
    }
    return -1;
}

size_t binance_snapshot_events(struct binance *b, int64_t ts) {
    return book_events(&b->book, ts, &b->ev, &b->nev, &b->ev_cap);
}

/* Diffs that are already on their way are either in it (dropped) or go on from it, like after any. */
int binance_quiet_book(struct binance *b, int64_t ts) {
    b->nev = 0;
    b->ntouched[0] = b->ntouched[1] = 0;
    if (try_snapshot(b, 0)) return -1;
    binance_snapshot_events(b, ts);
    b->state = LIVE;
    b->kind = MSG_DEPTH;
    b->first_u = b->final_u = b->last_u;
    b->exch_ts = b->last_ts = ts;
    return 0;
}

struct apply_ctx { struct binance *b; int64_t ts; };

static int apply_level(void *ctx, int side, double price, double size) {
    struct apply_ctx *a = ctx;
    uint64_t id;
    touch(a->b, side, price);
    int act = book_set(&a->b->book, side, price, size, &id);
    if (act < 0) return 0;
    return push(a->b, zq_ev(a->ts, act, side, price, size, id, ZQ_MORE));
}

static int depth(struct binance *b, const char *d, const char *end) {
    uint64_t U, u, E;
    if (num(d, end, "\"U\":", &U) || num(d, end, "\"u\":", &u) || num(d, end, "\"E\":", &E)) return 0;
    int64_t ts = (int64_t)E * 1000000;
    b->kind = MSG_DEPTH;
    b->first_u = U;
    b->final_u = u;
    b->exch_ts = ts;

    for (;;) {
        if (b->state == NEED_SNAPSHOT && load_snapshot(b, U)) return -1;
        if (u <= b->last_u) { b->dropped++; return 0; }
        if (U <= b->last_u + 1) break;
        b->state = NEED_SNAPSHOT;           /* a message got lost */
        b->resyncs++;
    }
    if (ts < b->last_ts) b->backwards++;
    else b->last_ts = ts;

    if (b->state == SNAPSHOT_PENDING) {
        binance_snapshot_events(b, ts);
        b->state = LIVE;
    }
    struct apply_ctx a = { b, ts };
    const char *p = levels(find(d, end, "\"b\":"), end, ZQ_BID, apply_level, &a);
    if (!p || !levels(find(p, end, "\"a\":"), end, ZQ_ASK, apply_level, &a)) return -1;
    b->last_u = u;
    for (size_t i = 0; i < b->nev; i++) b->ev[i].bits |= ZQ_MORE;
    if (b->nev) b->ev[b->nev - 1].bits &= ~ZQ_MORE;
    return 0;
}

static int trade(struct binance *b, const char *d, const char *end) {
    uint64_t E, T;
    const char *p = find(d, end, "\"p\":\""), *q = find(d, end, "\"q\":\"");
    if (num(d, end, "\"E\":", &E) || num(d, end, "\"T\":", &T) || !p || !q) return 0;
    int64_t ts = (int64_t)T * 1000000;          /* when it traded, like Binance's own candles. E is when it was sent */
    b->kind = MSG_TRADE;
    b->exch_ts = (int64_t)E * 1000000;
    if (b->state != LIVE) { b->dropped++; return 0; }
    if (ts < b->last_ts) b->backwards++;
    else b->last_ts = ts;
    const char *e;
    int seller_hit = find(d, end, "\"m\":true") != NULL;
    return push(b, zq_ev(ts, ZQ_T, seller_hit ? ZQ_ASK : ZQ_BID, parse_decimal(p, &e), parse_decimal(q, &e), 0, 0));
}

int binance_handle(struct binance *b, const char *m, size_t n) {
    b->nev = 0;
    b->kind = MSG_NONE;
    b->ntouched[0] = b->ntouched[1] = 0;
    const char *end = m + n, *d = find(m, end, "\"data\":");
    if (!d) return 0;
    if (find(d, end, "\"e\":\"depthUpdate\"")) return depth(b, d, end);
    if (find(d, end, "\"e\":\"trade\"")) return trade(b, d, end);
    return 0;
}

int binance_open(struct binance *b, const char *symbol) {
    memset(b, 0, sizeof *b);
    size_t i;
    for (i = 0; symbol[i] && i < sizeof b->symbol - 1; i++) {
        b->symbol[i] = (char)toupper((unsigned char)symbol[i]);
        b->stream[i] = (char)tolower((unsigned char)symbol[i]);
    }
    book_clear(&b->book);
    char path[160];
    snprintf(path, sizeof path, "/stream?streams=%s@depth@100ms/%s@trade", b->stream, b->stream);
    return ws_open(&b->ws, WS_HOST, HTTPS_PORT, path);
}

void binance_close(struct binance *b) {
    conn_close(&b->ws);
    book_free(&b->book);
    free(b->ev);
    free(b->touched[0]);
    free(b->touched[1]);
}

/* "0.01000000" -> 2 */
static int decimals(const char *p) {
    const char *dot = strchr(p, '.');
    if (!dot) return 0;
    int last = 0;
    for (int i = 1; dot[i] >= '0' && dot[i] <= '9'; i++)
        if (dot[i] != '0') last = i;
    return last;
}

static int str_field(const char *body, const char *end, const char *key, char *out, size_t cap) {
    const char *p = find(body, end, key);
    if (!p) return -1;
    size_t i = 0;
    while (p < end && *p != '"' && i + 1 < cap) out[i++] = *p++;
    out[i] = 0;
    return 0;
}

int binance_symbol_json(const char *symbol, char *out, size_t cap) {
    char path[128], tick[32], step[32], base[16], quote[16];
    snprintf(path, sizeof path, "/api/v3/exchangeInfo?symbol=%s", symbol);
    size_t n;
    char *body = https_get(REST_HOST, path, &n);
    if (!body) return -1;
    const char *end = body + n;
    int bad = str_field(body, end, "\"tickSize\":\"", tick, sizeof tick) ||
              str_field(body, end, "\"stepSize\":\"", step, sizeof step) ||
              str_field(body, end, "\"baseAsset\":\"", base, sizeof base) ||
              str_field(body, end, "\"quoteAsset\":\"", quote, sizeof quote);
    free(body);
    if (bad) return -1;
    const char *e;
    int w = snprintf(out, cap,
                     "{\"symbol\":\"%s\",\"description\":\"%s/%s\",\"exchange\":\"binance\",\"type\":\"crypto\","
                     "\"dataLevel\":\"l2\",\"priceFormat\":{\"precision\":%d,\"minTick\":%.10g},\"volumePrecision\":%d}",
                     symbol, base, quote, decimals(tick), parse_decimal(tick, &e), decimals(step));
    return w > 0 && (size_t)w < cap ? 0 : -1;
}
