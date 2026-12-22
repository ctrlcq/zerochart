#define _GNU_SOURCE
#include "heat.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static const struct span NOTHING = { INT64_MAX, INT64_MIN };

/* Straight from the kernel: mremap moves pages, not bytes, so growing never copies, and the
 * start can go without moving the rest. Memory is only used once there's something in it. */
int tape_add(struct tape *t, const struct zq_event *ev, size_t n) {
    if (t->n + n > t->cap) {
        size_t was = t->cap * sizeof *ev, len = was + ((size_t)64 << 20);
        while (len < (t->n + n) * sizeof *ev) len *= 2;
        void *m = was ? mremap(t->own, was, len, MREMAP_MAYMOVE)
                      : mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) return -1;
        t->ev = t->own = m;
        t->cap = len / sizeof *ev;
    }
    memcpy(t->own + t->n, ev, n * sizeof *ev);
    t->n += n;
    return 0;
}

static_assert(CHECKPOINT * sizeof(struct zq_event) % 65536 == 0, "");       /* whole pages */

void tape_trim(struct tape *t, size_t n) {
    if (!n) return;
    munmap(t->own, n * sizeof *t->own);
    t->ev = t->own += n;
    t->n -= n;
    t->cap -= n;
}

/* ---- the ladder */

static int64_t tick_of(const struct ladder *l, double price) { return llround(price / l->tick); }

/* Sizes and bits of both sides, all in one piece. */
static size_t ladder_bytes(int64_t n) {
    return 2 * ((size_t)n * sizeof(float) + ((size_t)n / 64 + 1) * 8) + ((size_t)n / 4096 + 1) * 8;
}

static void ladder_free(struct ladder *l) {
    if (l->n) munmap(l->size[0], ladder_bytes(l->n));
    l->n = 0;
}

/* An empty one. -1: out of memory. Only pages with a level on them take any: that's a few MB of
 * hundreds, as long as they're small ones. */
static int ladder_make(struct ladder *l, double tick, int64_t base, int64_t n) {
    ladder_free(l);
    *l = (struct ladder){ .tick = tick };
    float *p = mmap(NULL, ladder_bytes(n), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return -1;
    madvise(p, ladder_bytes(n), MADV_NOHUGEPAGE);
    uint64_t *bits = (uint64_t *)(void *)(p + 2 * n);
    for (int s = 0; s < 2; s++) l->size[s] = p + s * n, l->has[s] = bits + s * (n / 64 + 1);
    l->some = bits + 2 * (n / 64 + 1);
    l->n = n;
    l->base = base;
    l->best[0] = -1;
    l->best[1] = n;
    l->lo = n;
    l->hi = -1;
    return 0;
}

/* From 0 to 4 times the price: coins do that in a day. If it's hundreds of millions of ticks, as
 * much of it as fits around the price. */
static int ladder_place(struct ladder *l, double price) {
    int64_t mid = tick_of(l, price), n = mid > 1 << 26 ? 1 << 28 : mid < 1024 ? 4096 : mid * 4;
    return ladder_make(l, l->tick, mid > n / 2 ? mid - n / 2 : 0, n);
}

/* The price in the message at event i. A book comes in any order, and its first level can be miles
 * away from where it trades. */
static double price_in(const struct tape *t, size_t i) {
    double bid = 0, ask = INFINITY;
    do {
        const struct zq_event *e = &t->ev[i];
        if (zq_action(e) > ZQ_M || !(e->size > 0)) continue;
        if (zq_side(e) == ZQ_BID) bid = fmax(bid, e->price);
        else ask = fmin(ask, e->price);
    } while (zq_flags(&t->ev[i]) & ZQ_MORE && ++i < t->n);
    return bid > 0 && ask < INFINITY ? (bid + ask) / 2 : bid > 0 ? bid : ask;
}

/* The same slots as another. */
static int ladder_like(struct ladder *l, const struct ladder *o) {
    return l->n == o->n && l->base == o->base ? 0 : ladder_make(l, o->tick, o->base, o->n);
}

/* The first word of `has` from w on that can have a level in it. -1: that was the last. */
static inline int64_t next_word(const struct ladder *l, int64_t w) {
    if (w > l->hi >> 6) return -1;
    int64_t i = w >> 6;
    uint64_t b = l->some[i] & ~0ull << (w & 63);
    while (!b) {
        if (++i > l->hi >> 12) return -1;
        b = l->some[i];
    }
    return i * 64 + __builtin_ctzll(b);
}

static void ladder_clear(struct ladder *l) {
    if (!l->n) return;
    for (int64_t w = next_word(l, l->lo >> 6); w >= 0; w = next_word(l, w + 1))
        for (int s = 0; s < 2; s++) {
            for (uint64_t b = l->has[s][w]; b; b &= b - 1) l->size[s][w * 64 + __builtin_ctzll(b)] = 0;
            l->has[s][w] = 0;
        }
    for (int64_t i = l->lo >> 12; i <= l->hi >> 12; i++) l->some[i] = 0;
    l->best[0] = -1;
    l->best[1] = l->n;
    l->lo = l->n;
    l->hi = -1;
}

static void ladder_put(struct ladder *l, int side, int64_t i, float size) {
    uint64_t *w = &l->has[side][i >> 6], bit = 1ull << (i & 63);
    l->size[side][i] = size;
    if (size == 0) { *w &= ~bit; return; }
    *w |= bit;
    l->some[i >> 12] |= 1ull << (i >> 6 & 63);
}

/* Returns the slot it set, -1 if none. */
static int64_t ladder_set(struct ladder *l, int side, double price, float size) {
    int64_t i = tick_of(l, price) - l->base;
    if (i < 0 || i >= l->n) return -1;
    ladder_put(l, side, i, size);
    if (size > 0) {
        if (i < l->lo) l->lo = i;
        if (i > l->hi) l->hi = i;
    }
    int64_t *b = &l->best[side];                /* gone: the next one, 64 slots at a time where there's nothing */
    const uint64_t *has = l->has[side];
    if (side == ZQ_BID) {
        if (size > 0 && i > *b) *b = i;
        else if (size == 0 && i == *b)
            while (*b >= 0 && l->size[0][*b] == 0) *b = has[*b >> 6] ? *b - 1 : (*b & ~63) - 1;
    } else {
        if (size > 0 && i < *b) *b = i;
        else if (size == 0 && i == *b)
            while (*b < l->n && l->size[1][*b] == 0) *b = has[*b >> 6] ? *b + 1 : (*b | 63) + 1;
        if (*b > l->n) *b = l->n;
    }
    return i;
}

/* ---- colour: black, deep blue, blue, cyan, yellow, orange, red, quiet to busy. Depth's, from black */

/* By liquidity over the reference, 0 to 1 in 4096 steps. The contrast is in the table: a power of
 * 1/2, the square root, lifts thin levels out of the black. A higher one leaves them there. */
#define SHADES 4096
static uint8_t lut[SHADES][3];

void heat_palette(float x, uint8_t rgb[3]) {
    static const float stop[][4] = { { 0, 0, 0, 0 },          { .2f, 10, 30, 120 },   { .45f, 20, 110, 230 },
                                     { .65f, 30, 200, 220 },  { .82f, 240, 225, 60 }, { .94f, 245, 140, 30 },
                                     { 1, 230, 40, 40 } };
    x = x > 0 ? x < 1 ? x : 1 : 0;
    int s = 0;
    while (x > stop[s + 1][0]) s++;
    float f = (x - stop[s][0]) / (stop[s + 1][0] - stop[s][0]);
    for (int c = 0; c < 3; c++) rgb[c] = (uint8_t)(stop[s][c + 1] + f * (stop[s + 1][c + 1] - stop[s][c + 1]));
}

static void make_lut(float power) {
    for (int i = 0; i < SHADES; i++) heat_palette((int)(powf(i / (float)(SHADES - 1), power) * 255) / 255.f, lut[i]);
}

/* scale = (SHADES - 1) / ref. Locals all round below: writes through a byte pointer could
 * change anything as far as the compiler knows, so fields would be reloaded every pixel. */
static inline const uint8_t *shade(float v, float scale) {
    float x = v * scale;
    x = x > 0 ? x : 0;                          /* written so they become min/max, not branches */
    x = x < SHADES - 1 ? x : SHADES - 1;
    return lut[(int)x];
}

/* The rows of band i in one column. The last band can stick out at the bottom. */
static inline void band_fill(uint8_t *col, size_t stride, int i, int px, int hb, const uint8_t *c) {
    for (int r = i * px, end = r + px < hb ? r + px : hb; r < end; r++) memcpy(col + r * stride, c, 3);
}

static void color(struct heat *h, int64_t slot) {
    const float *c = h->cell + slot * h->hb;
    uint8_t *p = h->pix + slot * 3;
    float scale = (SHADES - 1) / h->ref;
    for (int i = 0; i < h->nb; i++) band_fill(p, (size_t)h->w * 3, i, h->px, h->hb, shade(c[i], scale));
}

/* The column before, plus the bands that changed. Neighbours share cache lines, so the copy
 * is cheap where colouring every band isn't. */
static void color_from(struct heat *h, int64_t slot, int64_t prev) {
    size_t stride = (size_t)h->w * 3;
    uint8_t *pix = h->pix;
    int hb = h->hb, px = h->px, n = h->nchanged;
    const int *changed = h->changed;
    if (prev != slot) {
        const uint8_t *q = pix + prev * 3;
        uint8_t *p = pix + slot * 3;
        for (int r = 0; r < hb; r++) memcpy(p + r * stride, q + r * stride, 3);
    }
    const float *c = h->cell + slot * hb;
    float scale = (SHADES - 1) / h->ref;
    for (int i = 0; i < n; i++) band_fill(pix + slot * 3, stride, changed[i], px, hb, shade(c[changed[i]], scale));
}

/* Columns s0..s1-1 at once, in blocks of about 64x64 pixels: cells are stored down columns and
 * pixels along rows, and a block of each fits in the L1 cache. */
static void color_span(struct heat *h, int s0, int s1) {
    size_t stride = (size_t)h->w * 3;
    const float *cell = h->cell;
    uint8_t *pix = h->pix;
    int hb = h->hb, px = h->px, nb = h->nb, many = px < 64 ? 64 / px : 1;
    float scale = (SHADES - 1) / h->ref;
    for (int a = s0; a < s1; a += 64) {
        int b = a + 64 < s1 ? a + 64 : s1;
        for (int i0 = 0; i0 < nb; i0 += many) {
            int i1 = i0 + many < nb ? i0 + many : nb;
            for (int s = a; s < b; s++) {
                const float *c = cell + (size_t)s * hb;
                for (int i = i0; i < i1; i++) band_fill(pix + s * 3, stride, i, px, hb, shade(c[i], scale));
            }
        }
    }
}

/* Slots 0..w-1 on 4 cores: for work on every pixel, where a slot only touches its own. A zoom
 * has to be drawn within a frame or two, and starting a thread is a few µs. */
struct part { struct heat *h; void (*f)(struct heat *, int, int); int a, b; };
static void *part_run(void *arg) {
    struct part *p = arg;
    p->f(p->h, p->a, p->b);
    return NULL;
}
static void on_cores(struct heat *h, void (*f)(struct heat *, int, int)) {
    enum { N = 4 };
    struct part p[N];
    pthread_t id[N];
    for (int i = 0; i < N; i++) {
        p[i] = (struct part){ h, f, h->w * i / N, h->w * (i + 1) / N };
        if (i == N - 1 || pthread_create(&id[i], NULL, part_run, &p[i])) part_run(&p[i]), id[i] = pthread_self();
    }
    for (int i = 0; i < N; i++)
        if (!pthread_equal(id[i], pthread_self())) pthread_join(id[i], NULL);
}

static void color_all(struct heat *h) { on_cores(h, color_span); }

/* ---- the heatmap */

int heat_init(struct heat *h, double tick) {
    if (!lut[SHADES - 1][0]) make_lut(.5f);
    memset(h, 0, sizeof *h);
    h->book.tick = tick > 0 ? tick : 0.01;
    h->dt = 100000000;               /* 100 ms a column, Binance's pace */
    h->min_px = 5;
    heat_zoom(h, h->book.tick);
    h->ref = 1;
    h->dot = 4;
    h->dirty[0] = h->dirty[1] = NOTHING;
    h->prev = -1;
    return 0;
}

#define HELPERS 5               /* threads for a rebuild, besides this one */

static void free_view(struct heat *h) {
    free(h->cell);
    free(h->pix);
    free(h->comp);
    for (int s = 0; s < 2; s++) free(h->best_px[s]);
    free(h->slot_k);
    free(h->changed);
    free(h->is_changed);
    for (struct heat *w = h->helper; w && w < h->helper + HELPERS; w++) {
        free(w->changed);
        free(w->is_changed);
        w->changed = NULL;
        w->is_changed = NULL;
    }
}

static void free_checkpoint(struct checkpoint *c) {
    for (int s = 0; s < 2; s++) free(c->at[s]), free(c->size[s]);
}

void heat_free(struct heat *h) {
    free_view(h);
    free(h->dots);
    free(h->tr);
    ladder_free(&h->book);
    for (struct heat *w = h->helper; w && w < h->helper + HELPERS; w++) ladder_free(&w->book);
    free(h->helper);
    for (size_t i = 0; i < h->ncp; i++) free_checkpoint(&h->cp[i]);
    free(h->cp);
}

/* No column to start from: the next one sums every band. */
static void forget(struct heat *h) {
    for (int i = 0; i < h->nchanged; i++) h->is_changed[h->changed[i]] = 0;
    h->nchanged = 0;
    h->prev = -1;
}

/* Nothing on screen holds a column any more. The cells and pixels stay: replay draws or
 * clears every column before anything shows it. */
static void blank(struct heat *h) {
    for (int i = 0; i < h->w; i++) {
        h->slot_k[i] = INT64_MIN;
        h->best_px[0][i] = h->best_px[1][i] = NAN;
    }
    h->all_dirty = 1;
    forget(h);
}

static void mark(struct heat *h, int64_t a, int64_t b) {
    struct span *near = NULL;                   /* into the one that grows least */
    int64_t least = INT64_MAX;
    for (struct span *s = h->dirty; s < h->dirty + 2; s++) {
        int64_t grows = b - a + 64;             /* or a new one, if it's not next to the other */
        if (s->lo <= s->hi) grows = (a < s->lo ? s->lo - a : 0) + (b > s->hi ? b - s->hi : 0);
        if (grows < least) least = grows, near = s;
    }
    if (a < near->lo) near->lo = a;
    if (b > near->hi) near->hi = b;
}

/* Trade dots: sized by the cube root of the size, against the average trade when it happened. */
static float dot_radius(float dot, const struct dot *d) {
    float r = dot * cbrtf((d->buy + d->sell) / d->scale) * .5f;
    return r < dot * .6f ? dot * .6f : r > dot * 4 ? dot * 4 : r;
}

/* how far any dot can reach from its column */
static int reach(const struct heat *h) { return (int)ceilf(h->dot * 4 + 1); }

int heat_resize(struct heat *h, int w, int rows) {
    free_view(h);
    h->w = w;
    h->h = rows;
    h->hb = rows * 3;
    h->view = rows;
    h->cell = calloc((size_t)w * h->hb, sizeof *h->cell);
    h->pix = calloc((size_t)w * h->hb, 3);
    h->comp = calloc((size_t)w * h->hb, 3);
    for (int s = 0; s < 2; s++) h->best_px[s] = malloc((size_t)w * sizeof(double));
    h->slot_k = malloc((size_t)w * sizeof(int64_t));
    h->changed = malloc((size_t)h->hb * sizeof(int));
    h->is_changed = calloc((size_t)h->hb, 1);
    h->nchanged = 0;
    if (!h->cell || !h->pix || !h->comp || !h->best_px[0] || !h->best_px[1] || !h->slot_k || !h->changed ||
        !h->is_changed)
        return -1;
    heat_zoom(h, h->dp);
    blank(h);
    return 0;
}

double heat_snap(const struct heat *h, double dp, int64_t *band, int *px) {
    static const int ROUND[] = { 1, 2, 5 };
    double tick = h->book.tick, rows = tick / dp;
    int64_t b = 1, p = 1, most = h->min_px * 4;         /* a tick can't get bigger than that */
    for (int i = 1; rows < h->min_px - 1e-6 && p < 1000000000000; i++) {    /* the first that's tall enough */
        int64_t was = b;
        if (i % 3 == 0) p *= 10;
        b = p * ROUND[i % 3];
        rows = (double)b * tick / dp;
        most = (h->min_px * b - 1) / was;               /* any taller and the one before would do */
    }
    *px = rows < (double)most ? (int)lround(rows) : (int)most;
    *band = b;
    return (double)b * tick / *px;
}

void heat_zoom(struct heat *h, double dp) {
    h->dp = heat_snap(h, dp, &h->band, &h->px);
    h->nb = (h->hb + h->px - 1) / h->px;
    forget(h);
}

/* Prices are often exactly on the edge of a row: the bit extra keeps rounding from picking the
 * one before. */
static double row_at(double top, double dp, double price) { return floor((top - price) / dp + 1e-6); }

/* As an int. Way off the picture it can be more than fits in one: BTCIDR costs 800 million ticks. */
static int row_near(double top, double dp, double price) { return (int)fmax(fmin(row_at(top, dp, price), 1e6), -1e6); }

/* Ladder slot i changed: so did its band. Past a quarter of them, summing them all is as quick. */
static void touch(struct heat *h, int64_t i) {
    if (h->prev < 0) return;
    int64_t d = h->b0 - 1 - i, r = d / h->band;
    if (d < 0 || r >= h->nb || h->is_changed[r]) return;
    if (h->nchanged >= h->nb / 4) { forget(h); return; }
    h->is_changed[r] = 1;
    h->changed[h->nchanged++] = (int)r;
}

/* Ladder slots b-m..b-1, 8 sums side by side so it vectorises. Both ways of making a column
 * use this, so they add in the same order and come out the same. */
static float band_sum(const struct ladder *l, int64_t b, int64_t m) {
    int64_t a = b - m, e = b < l->n ? b : l->n, i = a < 0 ? 0 : a;
    float acc[8] = { 0 }, sum = 0;
    while (i < e) {
        int64_t to = e;
        if (m >= 64) {                          /* zoomed out: most of it is empty */
            int64_t w = next_word(l, i >> 6);
            if (w < 0 || w * 64 >= e) break;
            if (w > i >> 6) i = w * 64;
            if (w * 64 + 64 < e) to = w * 64 + 64;
        }
        for (; i + 8 <= to; i += 8)
            for (int j = 0; j < 8; j++) acc[j] += l->size[0][i + j] + l->size[1][i + j];
        for (; i < to; i++) sum += l->size[0][i] + l->size[1][i];
    }
    for (int j = 0; j < 8; j++) sum += acc[j];
    return sum;
}

/* Column k becomes the book as it is now: every band sums the levels in it. */
static void raster(struct heat *h, int64_t k) {
    int64_t slot = k % h->w;
    float *col = h->cell + slot * h->hb;
    h->slot_k[slot] = k;
    mark(h, k, k);
    const struct ladder *l = &h->book;
    h->best_px[0][slot] = h->best_px[1][slot] = NAN;
    if (!l->n) {
        memset(col, 0, (size_t)h->nb * sizeof *col);
        color(h, slot);
        forget(h);
        return;
    }
    int64_t b0 = llround(h->top / l->tick) - l->base, m = h->band, prev = h->prev;
    int incremental = prev >= 0 && h->b0 == b0;
    if (incremental) {
        if (prev != slot) memcpy(col, h->cell + prev * h->hb, (size_t)h->nb * sizeof *col);
        for (int i = 0; i < h->nchanged; i++) col[h->changed[i]] = band_sum(l, b0 - h->changed[i] * m, m);
    } else {
        for (int i = 0; i < h->nb; i++) col[i] = band_sum(l, b0 - i * m, m);
    }
    h->b0 = b0;
    if (l->best[0] >= 0) h->best_px[0][slot] = (l->best[0] + l->base) * l->tick;
    if (l->best[1] < l->n) h->best_px[1][slot] = (l->best[1] + l->base) * l->tick;
    if (!h->bulk) {                             /* a rebuild colours them all at the end */
        if (incremental) color_from(h, slot, prev);
        else color(h, slot);
    }
    forget(h);
    h->prev = slot;             /* the next column starts from this one */
}

/* The columns before k are done: they get the book as it is. The ones before `from` don't need
 * it: they're drawn already, or scroll off before anyone sees them. */
static void advance_to(struct heat *h, int64_t k, int64_t from) {
    if (h->k < from) h->k = k < from ? k : from;
    for (; h->k < k; h->k++) raster(h, h->k);
}

/* ---- trades */

#define GRID 2                  /* times h->dot: trades closer than that are one bubble */
/* A small bubble is 1/100 of what usually trades in the time it covers. Zoomed in that can be less
 * than a trade: then it's 1/4 of the average one. */
#define USUAL .01f
#define SMALL .25f
#define MEMORY 600.f            /* seconds that "usually" looks back */

static void set_grid(struct heat *h) {
    double ticks = h->dot * GRID * h->dp / h->book.tick;
    h->cell_w = h->dot * GRID > 1 ? (int)lroundf(h->dot * GRID) : 1;
    h->cell_t = ticks > 1 ? llround(ticks) : 1;
}

/* The trades in what's new on the tape. */
static void find_trades(struct heat *h, const struct tape *t, size_t n) {
    for (; h->looked < n; h->looked++) {
        const struct zq_event *e = &t->ev[h->looked];
        float size = (float)e->size, d = 0;
        if (zq_action(e) != ZQ_T || !(size > 0)) continue;
        if (h->ntr == h->tr_cap && h->tr0 > h->ntr / 2) {   /* room at the start: the tape lost those */
            h->ntr -= h->tr0;
            memmove(h->tr, h->tr + h->tr0, h->ntr * sizeof *h->tr);
            h->tr0 = 0;
        } else if (h->ntr == h->tr_cap) {
            size_t cap = h->tr_cap ? h->tr_cap * 2 : 65536;
            struct trade *tr = realloc(h->tr, cap * sizeof *tr);
            if (!tr) return;
            h->tr = tr;
            h->tr_cap = cap;
        }
        struct trade was = h->ntr > h->tr0 ? h->tr[h->ntr - 1] : (struct trade){ .ts = e->ts, .avg = size };
        int64_t ts = e->ts > was.ts ? e->ts : was.ts;       /* mostly ascending: here always */
        if (ts > was.ts) {
            d = (float)(ts - was.ts) / 1e9f;
            if (d > 10) d = 10;                 /* longer than that is a hole, not a quiet market */
            float left = expf(-d / MEMORY);
            was.vol *= left;
            was.secs *= left;
        }
        h->tr[h->ntr++] = (struct trade){ ts, (int32_t)llround(e->price / h->book.tick), (uint32_t)h->looked + h->dropped,
                                          zq_side(e) == ZQ_BID ? size : -size, was.avg + (size - was.avg) * .01f,
                                          was.vol + size, was.secs + d };
    }
}

/* The first trade in column k or later, from tr0. */
static size_t trade_at(const struct heat *h, int64_t k) {
    size_t lo = h->tr0, hi = h->ntr;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (h->tr[m].ts < k * h->dt) lo = m + 1;
        else hi = m;
    }
    return lo - h->tr0;
}

static void mark_dot(struct heat *h, const struct dot *d) {
    int r = (int)ceilf(dot_radius(h->dot, d) + 1);
    mark(h, d->col - r, d->col + r);
}

/* Trades a..b-1 (from tr0) into the bubbles at the end of h->dots. show: mark what changes. */
static void add_trades(struct heat *h, size_t a, size_t b, int show) {
    int64_t span = h->cell_w * h->dt;
    double tick = h->book.tick;
    for (const struct trade *q = h->tr + h->tr0 + a, *end = h->tr + h->tr0 + b; q < end; q++) {
        int64_t cell = q->ts / span, level = q->tick / h->cell_t;
        float size = fabsf(q->size);
        struct dot *d = NULL;
        for (size_t i = h->ndots; !d && i-- && h->dots[i].cell == cell;)
            if (h->dots[i].level == level) d = &h->dots[i];
        if (d) {
            if (show) mark_dot(h, d);           /* it grows, and its middle moves */
        } else {
            if (h->ndots == h->dots_cap) {
                size_t cap = h->dots_cap ? h->dots_cap * 2 : 4096;
                struct dot *n = realloc(h->dots, cap * sizeof *n);
                if (!n) return;
                h->dots = n;
                h->dots_cap = cap;
            }
            d = &h->dots[h->ndots++];
            *d = (struct dot){ .cell = cell, .level = level };
        }
        /* Where the tape starts, what's usual isn't known yet: there it's decided a bit later. */
        float secs = (float)span / 1e9f;
        if (!d->scale || q->secs < 60 || q->secs < secs) {
            float usual = q->vol / (q->secs > 1 ? q->secs : 1) * secs * USUAL;
            d->scale = usual > q->avg * SMALL ? usual : q->avg * SMALL;
        }
        if (q->size > 0) d->buy += size;
        else d->sell += size;
        double share = size / (d->buy + d->sell);
        d->price += (q->tick * tick - d->price) * share;
        d->off += ((double)(q->ts - cell * span) - d->off) * share;
        d->col = cell * h->cell_w + (int64_t)(d->off / (double)h->dt);
        if (show) mark_dot(h, d);
    }
}

/* The bubbles of every cell that reaches into the screen. What's there already stays, only the
 * rest gets made. A cell always has all its trades, also the ones past the newest column. */
static void dots_goto(struct heat *h) {
    if (!h->cell_w) set_grid(h);
    int64_t first = (h->k - h->w + 1 - reach(h)) / h->cell_w - 1, last = h->k / h->cell_w;
    size_t lo = trade_at(h, (first < 0 ? 0 : first) * h->cell_w), hi = trade_at(h, (last + 1) * h->cell_w);
    int show = !h->all_dirty;
    if (hi < h->dot_hi) {                       /* went back: these start after the right edge now */
        while (h->ndots && h->dots[h->ndots - 1].cell > last) h->ndots--;
        h->dot_hi = hi;
        if (show) mark(h, h->k - reach(h), h->k);
    }
    if (lo >= h->dot_hi || hi <= h->dot_lo) {   /* none of them are on screen */
        h->ndots = 0;
        h->dot_lo = h->dot_hi = lo;
    }
    if (lo < h->dot_lo) {                       /* new ones on the left: made at the end, then moved */
        size_t old = h->ndots;
        add_trades(h, lo, h->dot_lo, show);
        size_t n = h->ndots - old;
        struct dot *d = malloc((n ? n : 1) * sizeof *d);
        if (!d) { h->ndots = old; return; }
        memcpy(d, h->dots + old, n * sizeof *d);
        memmove(h->dots + n, h->dots, old * sizeof *d);
        memcpy(h->dots, d, n * sizeof *d);
        free(d);
        h->dot_lo = lo;
    } else if (lo > h->dot_lo) {                /* scrolled off: once it's a lot of them */
        size_t i = 0;
        while (i < h->ndots && h->dots[i].cell < first) i++;
        if (i > h->ndots / 4) {
            h->ndots -= i;
            memmove(h->dots, h->dots + i, h->ndots * sizeof *h->dots);
            h->dot_lo = lo;
        }
    }
    if (hi > h->dot_hi) add_trades(h, h->dot_hi, hi, show);
    h->dot_hi = hi;
}

/* ---- checkpoints */

static void checkpoint(struct heat *h) {
    if (h->ncp && h->cp[h->ncp - 1].cursor >= h->cursor) return;     /* have it */
    if (h->ncp == h->cp_cap) {
        size_t cap = h->cp_cap ? h->cp_cap * 2 : 64;
        struct checkpoint *c = realloc(h->cp, cap * sizeof *c);
        if (!c) return;
        h->cp = c;
        h->cp_cap = cap;
    }
    struct checkpoint *c = &h->cp[h->ncp];
    const struct ladder *l = &h->book;
    memset(c, 0, sizeof *c);
    c->cursor = h->cursor;
    c->clock = h->clock;
    for (int s = 0; s < 2 && l->n; s++) {
        size_t n = 0;
        for (int64_t w = next_word(l, l->lo >> 6); w >= 0; w = next_word(l, w + 1))
            n += (size_t)__builtin_popcountll(l->has[s][w]);
        c->at[s] = malloc((n ? n : 1) * sizeof(int32_t));
        c->size[s] = malloc((n ? n : 1) * sizeof(float));
        if (!c->at[s] || !c->size[s]) return;
        for (int64_t w = next_word(l, l->lo >> 6); w >= 0; w = next_word(l, w + 1))
            for (uint64_t b = l->has[s][w]; b; b &= b - 1) {
                int64_t i = w * 64 + __builtin_ctzll(b);
                c->at[s][c->n[s]] = (int32_t)i;
                c->size[s][c->n[s]++] = l->size[s][i];
            }
    }
    h->ncp++;
}

static void restore(struct heat *h, const struct checkpoint *c) {
    struct ladder *l = &h->book;
    ladder_clear(l);
    forget(h);
    for (int s = 0; s < 2; s++)
        for (size_t i = 0; i < c->n[s]; i++) {
            int64_t at = c->at[s][i];
            ladder_put(l, s, at, c->size[s][i]);
            if (at < l->lo) l->lo = at;
            if (at > l->hi) l->hi = at;
            if (s == 0 && at > l->best[0]) l->best[0] = at;
            if (s == 1 && at < l->best[1]) l->best[1] = at;
        }
    h->cursor = c->cursor;
    h->clock = c->clock;
}

size_t heat_trim(struct heat *h, size_t most) {
    size_t i = 0;
    while (i + 1 < h->ncp && h->cp[i + 1].cursor <= most) i++;
    size_t n = i < h->ncp ? h->cp[i].cursor : 0;
    if (!n || n > most) return 0;
    for (size_t j = 0; j < i; j++) free_checkpoint(&h->cp[j]);
    h->ncp -= i;
    memmove(h->cp, h->cp + i, h->ncp * sizeof *h->cp);
    for (size_t j = 0; j < h->ncp; j++) h->cp[j].cursor -= n;
    h->cursor -= h->cursor < n ? h->cursor : n;
    h->looked -= h->looked < n ? h->looked : n;
    h->dropped += (uint32_t)n;
    size_t was = h->tr0;                        /* and its trades */
    while (h->tr0 < h->ntr && (int32_t)(h->tr[h->tr0].at - h->dropped) < 0) h->tr0++;
    size_t lost = h->tr0 - was;
    h->dot_lo -= h->dot_lo < lost ? h->dot_lo : lost;
    h->dot_hi -= h->dot_hi < lost ? h->dot_hi : lost;
    return n;
}

void heat_cut(struct heat *h, size_t n) {
    while (h->ncp && h->cp[h->ncp - 1].cursor > n) free_checkpoint(&h->cp[--h->ncp]);
    while (h->ntr > h->tr0 && h->tr[h->ntr - 1].at - h->dropped >= n) h->ntr--;
    if (h->looked > n) h->looked = n;
    h->ndots = h->dot_lo = h->dot_hi = 0;
}

/* ---- moving through time */

/* A new book this long after the last event: nobody was recording. What the book did in between
 * isn't known, so those columns stay empty. */
#define HOLE 1000000000LL

/* Columns a..b-1: before there was any data. */
static void draw_nothing(struct heat *h, int64_t a, int64_t b) {
    for (int64_t k = a < 0 ? 0 : a; k < b; k++) {
        int64_t s = k % h->w;
        h->slot_k[s] = INT64_MIN;
        h->best_px[0][s] = h->best_px[1][s] = NAN;
        memset(h->cell + s * h->hb, 0, (size_t)h->nb * sizeof *h->cell);
        for (int r = 0; r < h->hb; r++) memset(h->pix + ((size_t)r * h->w + s) * 3, 0, 3);
        mark(h, k, k);
    }
}

/* Apply events up to column `end` and make that the newest one, drawing from..end. 1 if anything
 * changed. */
static int apply(struct heat *h, const struct tape *t, size_t n, int64_t end, int64_t from) {
    size_t start = h->cursor;
    int64_t k0 = h->k, at = h->clock / h->dt;
    if (h->clock > 0 && at > h->k) {            /* the book is from later: the tape lost its start, so
                                                 * nothing is known before it */
        draw_nothing(h, h->k + 1 > from ? h->k + 1 : from, at > end ? end + 1 : at);
        h->k = at > end ? end : at;
        if (at > end) return 1;
    }
    for (; h->cursor < n; h->cursor++) {
        if (h->cursor % CHECKPOINT == 0 && !h->helping) checkpoint(h);
        const struct zq_event *e = &t->ev[h->cursor];
        int a = zq_action(e);
        int64_t clock = e->ts > h->clock ? e->ts : h->clock, k = clock / h->dt;
        if (a == ZQ_R && clock - h->clock > HOLE && k > h->k && end > h->k) {
            advance_to(h, h->k + 1, from);
            ladder_clear(&h->book), forget(h);
            h->clock = h->k * h->dt;
        }
        if (k > end) break;
        h->clock = clock;
        if (k > h->k) advance_to(h, k, from);
        else if (k < h->k && a != ZQ_T) {       /* it came late: the columns since then need it too */
            h->k = k;
            if (k < from) from = k > end - h->w ? k : end - h->w + 1;
        }
        if (a == ZQ_R) ladder_clear(&h->book), forget(h);
        else if (a == ZQ_A || a == ZQ_M || a == ZQ_C) {
            double mid = h->book.n ? 0 : price_in(t, h->cursor);
            if (mid > 0 && mid < INFINITY) ladder_place(&h->book, mid);
            int64_t i = ladder_set(&h->book, zq_side(e), e->price, a == ZQ_C ? 0 : (float)e->size);
            if (i >= 0) touch(h, i);
        }
    }
    if (end > h->k) advance_to(h, end, from);
    if (h->cursor == start && h->k == k0) return 0;
    raster(h, h->k);                           /* the newest one, so far */
    return 1;
}

/* How many checkpoints there are up to column k: the last of those is the one to start from.
 * 0: none, the book starts empty. */
static size_t checkpoint_at(const struct heat *h, int64_t k) {
    size_t lo = 0, hi = h->ncp;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (h->cp[m].clock / h->dt <= k) lo = m + 1;
        else hi = m;
    }
    return !lo && h->ncp && !h->cp[0].cursor ? 1 : lo;  /* the tape lost its start: this is it now */
}

/* Draw columns a..b from the checkpoint before them. The book ends up at b. */
static void draw_columns(struct heat *h, const struct tape *t, size_t n, int64_t a, int64_t b) {
    size_t i = checkpoint_at(h, a);
    if (i) {
        restore(h, &h->cp[i - 1]);
    } else {
        ladder_clear(&h->book);
        forget(h);
        h->cursor = 0;
        h->clock = 0;
    }
    h->k = h->clock > 0 ? h->clock / h->dt : h->cursor < n ? t->ev[h->cursor].ts / h->dt : b;
    if (h->k > b) {                             /* all before the tape starts: apply fills in the rest */
        draw_nothing(h, a, b + 1);
        h->k = b;
        return;
    }
    draw_nothing(h, a, h->k);
    if (!apply(h, t, n, b, a)) raster(h, h->k);
}

struct job { struct heat *h; const struct tape *t; size_t n; int64_t a, b; };
static void *job_run(void *arg) {
    struct job *j = arg;
    if (!apply(j->h, j->t, j->n, j->b, j->a)) raster(j->h, j->h->k);
    return NULL;
}

/* A helper has a book of its own and the rest is h's: the same screen, other columns of it. */
static int helper_start(struct heat *w, const struct heat *h, const struct checkpoint *c) {
    if (!w->changed) w->changed = malloc((size_t)h->hb * sizeof(int));
    if (!w->is_changed) w->is_changed = calloc((size_t)h->hb, 1);
    if (!w->changed || !w->is_changed || ladder_like(&w->book, &h->book)) return 0;
    struct heat own = *w;
    *w = *h;
    w->book = own.book;
    w->changed = own.changed;
    w->is_changed = own.is_changed;
    w->nchanged = 0;
    w->helping = 1;
    restore(w, c);
    w->k = w->clock / w->dt;
    return 1;
}

/* draw_columns on more cores: each draws what's between two checkpoints. This thread has the
 * newest ones, so the book it ends up with is the one to go on with. */
static void draw_all(struct heat *h, const struct tape *t, size_t n, int64_t a, int64_t b) {
    size_t lo = checkpoint_at(h, a), hi = checkpoint_at(h, b), parts = hi - lo + 1;
    struct job job[HELPERS];
    pthread_t id[HELPERS];
    int busy = 0;
    if (parts > HELPERS + 1) parts = HELPERS + 1;
    if (!h->helper) h->helper = calloc(HELPERS, sizeof *h->helper);
    if (!lo || !h->helper || !h->book.n) parts = 1;
    if (parts > 1) draw_nothing(h, a, h->cp[lo - 1].clock / h->dt);
    for (size_t i = 0; i + 1 < parts; i++) {
        const struct checkpoint *c = &h->cp[lo - 1 + (hi - lo) * i / parts], *next = &h->cp[lo - 1 + (hi - lo) * (i + 1) / parts];
        int64_t to = next->clock / h->dt - 1;
        if (to < a) continue;                   /* all of it in one column */
        struct heat *w = &h->helper[busy];
        job[busy] = (struct job){ w, t, n, a, to };
        if (!helper_start(w, h, c) || pthread_create(&id[busy], NULL, job_run, &job[busy])) break;
        busy++;
        a = to + 1;
    }
    draw_columns(h, t, n, a, b);
    for (int i = 0; i < busy; i++) pthread_join(id[i], NULL);
}

int heat_goto(struct heat *h, const struct tape *t, size_t n, int64_t end) {
    int64_t was = h->k, first = end - h->w + 1, old = was - h->w + 1;
    int changed = 1;
    find_trades(h, t, n);
    if (end < was) {                            /* back: what's still on screen is right */
        int64_t to = old <= end ? old - 1 : end;
        draw_columns(h, t, n, first, to);
        if (to < end) mark(h, old, old);        /* its best bid and ask join up with the one before */
        h->stale = to < end;
        h->k = end;
    } else if (end == was && h->stale) {
        changed = 0;                            /* looking at the past */
    } else {
        int64_t from = was > first ? was : first;
        size_t i = checkpoint_at(h, from);
        if (h->stale || (i && h->cp[i - 1].cursor > h->cursor)) draw_columns(h, t, n, from, end);
        else changed = apply(h, t, n, end, from);
        h->stale = 0;
    }
    size_t dots = h->dot_hi;
    dots_goto(h);
    return changed || h->dot_hi != dots;
}

void heat_rebuild(struct heat *h, const struct tape *t, size_t n, int64_t end) {
    if (h->ref_band) h->ref *= (float)h->band / (float)h->ref_band;     /* zoomed: so the scale doesn't jump */
    h->ref_band = h->band;
    blank(h);
    find_trades(h, t, n);
    h->bulk = 1;
    draw_all(h, t, n, end - h->w + 1, end);
    h->bulk = h->stale = 0;
    set_grid(h);
    h->ndots = h->dot_lo = h->dot_hi = 0;
    dots_goto(h);
    float ref = heat_sample_ref(h);             /* the colour scale first, so it's coloured once */
    if (ref > 0 && fabsf(ref / h->ref - 1) >= 0.3f) h->ref = ref;
    color_all(h);
}

void heat_center(struct heat *h, double price) {
    double band = (double)h->band * h->book.tick;       /* bands start at round prices */
    h->top = ceil((price + 0.5 * h->hb * h->dp) / band) * band;
    h->view = (h->hb - h->h) / 2;
    forget(h);
}

double heat_mid(const struct heat *h) {
    int64_t s = h->w ? h->k % h->w : 0;
    return h->w && h->slot_k[s] == h->k ? (h->best_px[0][s] + h->best_px[1][s]) / 2 : NAN;
}

int heat_range(const struct heat *h, double *lo, double *hi) {
    double a = INFINITY, b = -INFINITY;
    for (int64_t k = h->k - h->w + 1; k <= h->k; k++) {
        if (k < 0) continue;
        int64_t s = k % h->w;
        if (h->slot_k[s] != k) continue;
        if (h->best_px[0][s] < a) a = h->best_px[0][s];
        if (h->best_px[1][s] > b) b = h->best_px[1][s];
    }
    if (!(a <= b)) return 0;
    *lo = a;
    *hi = b;
    return 1;
}

float heat_level_at(const struct heat *h, int64_t k, int row, int *side) {
    int64_t s = k % h->w;
    if (k < 0 || h->slot_k[s] != k) return 0;
    double price = h->top - (row + .5) * h->dp, bid = h->best_px[0][s], ask = h->best_px[1][s];
    *side = isnan(bid) || (!isnan(ask) && price > (bid + ask) / 2) ? ZQ_ASK : ZQ_BID;
    return h->cell[s * h->hb + row / h->px];
}

/* The band a price is in, 0 at the top. -1 above that. */
static int band_at(const struct heat *h, double price) {
    int64_t below = llround(h->top / h->book.tick) - llround(price / h->book.tick);
    return below < 1 ? -1 : below > (int64_t)h->nb * h->band ? h->nb : (int)((below - 1) / h->band);
}

void heat_sizes(const struct heat *h, int i, int n, float side[2]) {
    int64_t s = h->k % h->w;
    side[ZQ_BID] = side[ZQ_ASK] = 0;
    if (h->slot_k[s] != h->k) return;
    const float *c = h->cell + s * h->hb;
    double best[2] = { h->best_px[0][s], h->best_px[1][s] };
    int bid = isnan(best[0]) ? h->nb : band_at(h, best[0]), ask = isnan(best[1]) ? -1 : band_at(h, best[1]);
    int64_t b0 = llround(h->top / h->book.tick) - h->book.base;
    for (int j = i < 0 ? 0 : i; j < i + n && j < h->nb; j++) {
        if (j < bid && j <= ask) { side[ZQ_ASK] += c[j]; continue; }
        if (j > ask && j >= bid) { side[ZQ_BID] += c[j]; continue; }
        /* Both in one band. Its column only has the sum: the book knows, unless it's an older one. */
        float bids = 0;
        if (h->stale) bids = c[j] / 2;
        for (int64_t l = b0 - (j + 1) * h->band; !h->stale && l < b0 - j * h->band; l++)
            if (l >= 0 && l < h->book.n) bids += h->book.size[ZQ_BID][l];
        bids = bids < c[j] ? bids : c[j];
        side[ZQ_BID] += bids;
        side[ZQ_ASK] += c[j] - bids;
    }
}

const struct dot *heat_dot_at(const struct heat *h, int64_t k, int row) {
    for (size_t i = h->ndots; i--;) {           /* the last one is drawn on top */
        const struct dot *d = &h->dots[i];
        if ((d->cell + 1) * h->cell_w < k - reach(h)) break;
        float dx = (float)(k - d->col), dy = (float)(row - row_at(h->top, h->dp, d->price)), r = dot_radius(h->dot, d) + 1;
        if (dx * dx + dy * dy <= r * r) return d;
    }
    return NULL;
}

static int cmp_float(const void *a, const void *b) {
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

/* "A lot" is a high percentile of what's shown. */
float heat_sample_ref(const struct heat *h) {
    static float sample[8192];
    size_t n = 0, step = (size_t)h->w * h->h / 8192 + 1;
    for (size_t i = 0; i < (size_t)h->w * h->h && n < 8192; i += step) {
        size_t slot = i / h->h, row = h->view + i % h->h;
        float v = h->cell[slot * h->hb + row / h->px];
        if (v > 0) sample[n++] = v;
    }
    if (!n) return h->ref;
    qsort(sample, n, sizeof *sample, cmp_float);
    return sample[n * 98 / 100];                /* higher, and one wall far out dims all the rest */
}

int heat_set_ref(struct heat *h, float ref) {
    if (ref <= 0 || fabsf(ref / h->ref - 1) < 0.3f) return 0;
    h->ref = ref;
    h->ref_band = h->band;
    color_all(h);
    h->all_dirty = 1;
    return 1;
}

void heat_contrast(struct heat *h, int steps) {
    make_lut(.5f * powf(1.25f, (float)steps));
    color_all(h);
    h->all_dirty = 1;
}

/* ---- what's drawn: the heatmap, best bid and ask, trades on top. Done a column at a time,
 * and only for the columns that changed. */

static const uint8_t BUY[3] = { 120, 255, 170 }, SELL[3] = { 255, 105, 105 },
                     LINE[2][3] = { { 60, 220, 120 }, { 240, 80, 80 } };

static void blend(uint8_t *p, const uint8_t *c, float a) {
    for (int i = 0; i < 3; i++) p[i] = (uint8_t)(p[i] + (c[i] - p[i]) * a);
}

/* The same over pixels that can be see-through (RGBA). */
static void blend4(uint8_t *p, const uint8_t *c, float a) {
    float under = p[3] / 255.f * (1 - a), all = a + under;
    for (int i = 0; i < 3; i++) p[i] = (uint8_t)((c[i] * a + p[i] * under) / all + .5f);
    p[3] = (uint8_t)(all * 255 + .5f);
}

/* Column dx of a trade's pie with radius r, its middle at row Y of `rows`: green for the share
 * bought aggressively, red for sold, clockwise from the top. Which side of the split a pixel is
 * on is a cross product, no angles. */
static void dot_column(const struct dot *d, float r, int dx, int Y, int rows, uint8_t *col, size_t stride,
                       void (*put)(uint8_t *, const uint8_t *, float)) {
    if (abs(dx) > r + 1) return;
    int R = (int)ceilf(r + 1);
    float bought = d->buy / (d->buy + d->sell), a = bought * 6.2831853f, sx = 0, sy = 0;
    if (bought > 0 && bought < 1) sx = sinf(a), sy = -cosf(a);
    float in2 = (r - .5f) * (r - .5f), out2 = (r + .5f) * (r + .5f);
    float ring2 = r >= 2.5f ? (r - 1) * (r - 1) : out2;         /* a 1 px dark rim, if there's room */
    for (int dy = -R; dy <= R; dy++) {
        float d2 = (float)(dx * dx + dy * dy);
        if (d2 >= out2 || Y + dy < 0 || Y + dy >= rows) continue;
        int buy;
        if (bought >= 1) buy = 1;
        else if (bought <= 0) buy = 0;
        else {
            int right = dx > 0 || (dx == 0 && dy < 0);             /* clockwise from the top by < 180° */
            float cr = dx * sy - dy * sx;                          /* > 0: before the split */
            buy = a <= 3.14159265f ? right && cr > 0 : right || cr > 0;
        }
        const uint8_t *c = buy ? BUY : SELL;
        uint8_t edge[3] = { (uint8_t)(c[0] / 3), (uint8_t)(c[1] / 3), (uint8_t)(c[2] / 3) };
        float cover = d2 <= in2 ? 1 : r + .5f - sqrtf(d2);         /* soft only on the rim */
        put(col + (size_t)(Y + dy) * stride, d2 > ring2 ? edge : c, cover * .9f);
    }
}

/* The rows best bid and ask are on (NAN: there's none). They're often a tick apart and a row is
 * more than that: the ask then goes one up, or it would hide the bid. */
struct best { double row[2]; };
static struct best best_rows(double top, double dp, double bid, double ask) {
    struct best b = { { row_at(top, dp, bid), row_at(top, dp, ask) } };
    if (b.row[1] >= b.row[0]) b.row[1] = b.row[0] - 1;
    return b;
}

/* One column of them, joined to the column before, on `rows` rows of `size` byte pixels. Going up
 * or down the two cover each other: up shows the bid, down the ask, so a rise is green and a drop
 * is red. *lo..*hi grow to the rows drawn on. */
static void best_column(uint8_t *col, size_t stride, int size, int rows, struct best was, struct best is, int *lo, int *hi) {
    for (int i = 0; i < 2; i++) {
        int s = is.row[0] < was.row[0] ? !i : i;
        double b = is.row[s], a = isnan(was.row[s]) ? b : was.row[s];
        double r0 = fmax(fmin(a, b), 0), r1 = fmin(fmax(a, b), rows - 1);      /* off the picture: to its edge */
        if (isnan(b) || r0 > r1) continue;
        const uint8_t c[4] = { LINE[s][0], LINE[s][1], LINE[s][2], 255 };
        for (int r = (int)r0; r <= (int)r1; r++) memcpy(col + r * stride, c, (size_t)size);
        if (r0 < *lo) *lo = (int)r0;
        if (r1 > *hi) *hi = (int)r1;
    }
}

/* Best bid and ask, and the trades, over column k: its heatmap is in comp already. */
static void overlay(struct heat *h, int64_t k) {
    int64_t slot = k % h->w;
    size_t stride = (size_t)h->w * 3;
    uint8_t *col = h->comp + slot * 3;
    if (h->slot_k[slot] == k) {
        int64_t ps = (k - 1) % h->w;
        int prev_ok = k >= 1 && h->slot_k[ps] == k - 1;
        struct best was = best_rows(h->top, h->dp, prev_ok ? h->best_px[0][ps] : NAN, prev_ok ? h->best_px[1][ps] : NAN);
        int lo = 0, hi = 0;                            /* not needed */
        best_column(col, stride, 3, h->hb, was, best_rows(h->top, h->dp, h->best_px[0][slot], h->best_px[1][slot]), &lo, &hi);
    }
    if (!h->ndots) return;
    int64_t from = (k - reach(h)) / h->cell_w, to = (k + reach(h)) / h->cell_w;
    size_t lo = 0, hi = h->ndots;                      /* dots are in the order of their cells */
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (h->dots[m].cell < from) lo = m + 1;
        else hi = m;
    }
    for (size_t i = lo; i < h->ndots && h->dots[i].cell <= to; i++) {
        const struct dot *d = &h->dots[i];
        dot_column(d, dot_radius(h->dot, d), (int)(k - d->col), row_near(h->top, h->dp, d->price), h->hb, col, stride,
                   blend);
    }
}

/* A column's heatmap into comp, black if the slot doesn't hold it. */
static void base(struct heat *h, int64_t k) {
    int64_t slot = k % h->w;
    size_t stride = (size_t)h->w * 3;
    uint8_t *p = h->comp + slot * 3;
    const uint8_t *q = h->pix + slot * 3;
    if (h->slot_k[slot] == k)
        for (int r = 0, hb = h->hb; r < hb; r++) memcpy(p + r * stride, q + r * stride, 3);
    else
        for (int r = 0, hb = h->hb; r < hb; r++) memset(p + r * stride, 0, 3);
}

/* Slots a..b-1, whatever they hold. */
static void compose_span(struct heat *h, int a, int b) {
    size_t stride = (size_t)h->w * 3;
    for (int r = 0; r < h->hb; r++) memcpy(h->comp + r * stride + a * 3, h->pix + r * stride + a * 3, (size_t)(b - a) * 3);
    for (int s = a; s < b; s++) {
        int64_t k = h->k - ((h->k - s) % h->w + h->w) % h->w;   /* the column that goes there */
        if (k < 0 || h->slot_k[s] != k) base(h, k < 0 ? s : k);
        if (k >= 0) overlay(h, k);
    }
}

int heat_compose(struct heat *h, struct span what[2]) {
    int64_t first = h->k - h->w + 1;
    if (first < 0) first = 0;
    int all = h->all_dirty, any = 0;
    h->all_dirty = 0;
    for (int i = 0; i < 2; i++) {
        struct span s = h->dirty[i];
        what[i] = (struct span){ s.lo > first ? s.lo : first, s.hi < h->k ? s.hi : h->k };
        h->dirty[i] = NOTHING;
    }
    if (all) {                                  /* the heatmap in one go, then the rest on top */
        on_cores(h, compose_span);
        return 2;
    }
    for (int i = 0; i < 2; i++)
        for (int64_t k = what[i].lo; k <= what[i].hi; k++) base(h, k), overlay(h, k), any = 1;
    return any;
}

/* ---- the same marks at any zoom */

void marks_take(struct marks *m, const struct heat *h) {
    if (m->w != h->w)
        for (int s = 0; s < 2; s++) free(m->best[s]), m->best[s] = malloc((size_t)h->w * sizeof(double));
    m->w = h->w;
    m->k = h->k;
    m->dt = h->dt;
    m->dot = h->dot;
    m->cell_w = h->cell_w;
    m->n = 0;
    if (!m->best[0] || !m->best[1]) { m->w = 0; return; }
    for (int i = 0; i < h->w; i++) {
        int64_t k = h->k - h->w + 1 + i, slot = k < 0 ? 0 : k % h->w;
        for (int s = 0; s < 2; s++) m->best[s][i] = h->slot_k[slot] == k ? h->best_px[s][slot] : NAN;
    }
    if (h->ndots > m->cap) {
        free(m->dots);
        m->dots = malloc(h->ndots * sizeof *m->dots);
        m->cap = m->dots ? h->ndots : 0;
        if (!m->cap) return;
    }
    for (size_t i = 0; i < h->ndots; i++)
        if (h->dots[i].col > h->k - h->w - reach(h)) m->dots[m->n++] = h->dots[i];
}

void marks_free(struct marks *m) {
    free(m->best[0]);
    free(m->best[1]);
    free(m->dots);
    *m = (struct marks){ 0 };
}

static int covers(const struct marks *m, double t) {
    return m && m->w && t >= (double)(m->k - m->w + 1) * (double)m->dt && t < (double)(m->k + 1) * (double)m->dt;
}

/* Best bid and ask in column x. NAN: there's none, or it's not ours to draw. */
static struct best best_at(const struct marks *m, const struct marks *but, const struct cam *c, int w, int x) {
    double t = c->right - (w - x - .5) * c->dt;
    if (!covers(m, t) || covers(but, t)) return (struct best){ { NAN, NAN } };
    int64_t i = (int64_t)(t / (double)m->dt) - (m->k - m->w + 1);
    return best_rows(c->top, c->dp, m->best[0][i], m->best[1][i]);
}

void marks_draw(const struct marks *m, const struct marks *but, const struct cam *c, int w, int h, int x0, int tw,
                uint8_t *px, int *lo, int *hi) {
    if (!m->w) return;
    size_t stride = (size_t)tw * 4;
    struct best was = best_at(m, but, c, w, x0 - 1);
    for (int x = 0; x < tw; x++) {
        struct best is = best_at(m, but, c, w, x0 + x);
        best_column(px + x * 4, stride, 4, h, was, is, lo, hi);
        was = is;
    }
    /* the dots that reach into it, in the order they came */
    int far = (int)ceilf(m->dot * 4 + 1);
    double from = c->right - (w - x0 + far + 1) * c->dt, to = c->right - (w - x0 - tw - far - 1) * c->dt;
    double cell = (double)m->cell_w * (double)m->dt;
    size_t a = 0, b = m->n;
    while (a < b) {
        size_t mid = (a + b) / 2;
        if ((double)(m->dots[mid].cell + 1) * cell < from) a = mid + 1;
        else b = mid;
    }
    for (; a < m->n; a++) {
        const struct dot *d = &m->dots[a];
        double t = ((double)d->col + .5) * (double)m->dt;
        int x = (int)floor(w - (c->right - t) / c->dt) - x0;
        if ((double)d->cell * cell > to) break;
        if (covers(but, t)) continue;
        float r = dot_radius(m->dot, d);
        int R = (int)ceilf(r + 1), Y = row_near(c->top, c->dp, d->price);
        if (Y + R < 0 || Y - R >= h || x + R < 0 || x - R >= tw) continue;
        for (int i = x - R < 0 ? 0 : x - R; i <= x + R && i < tw; i++)
            dot_column(d, r, i - x, Y, h, px + i * 4, stride, blend4);
        if (Y - R < *lo) *lo = Y - R < 0 ? 0 : Y - R;
        if (Y + R > *hi) *hi = Y + R >= h ? h - 1 : Y + R;
    }
}
