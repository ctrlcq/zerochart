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

/* Placed on the first price seen: ±25% around it, deeper levels don't show anyway. */
static int ladder_place(struct ladder *l, double price) {
    int64_t n = (int64_t)(0.5 * price / l->tick);
    if (n < 4096) n = 4096;
    if (n > 1 << 22) n = 1 << 22;
    for (int s = 0; s < 2; s++) {
        free(l->size[s]);
        free(l->has[s]);
        l->size[s] = calloc((size_t)n, sizeof(float));
        l->has[s] = calloc((size_t)n / 64 + 1, 8);
        if (!l->size[s] || !l->has[s]) return -1;
    }
    l->n = n;
    l->base = tick_of(l, price) - n / 2;
    l->best[0] = -1;
    l->best[1] = n;
    l->lo = n;
    l->hi = -1;
    return 0;
}

static void ladder_clear(struct ladder *l) {
    if (!l->n) return;
    for (int s = 0; s < 2; s++)
        for (int64_t w = l->lo >> 6; w <= l->hi >> 6; w++) {
            for (uint64_t b = l->has[s][w]; b; b &= b - 1) l->size[s][w * 64 + __builtin_ctzll(b)] = 0;
            l->has[s][w] = 0;
        }
    l->best[0] = -1;
    l->best[1] = l->n;
    l->lo = l->n;
    l->hi = -1;
}

static void ladder_put(struct ladder *l, int side, int64_t i, float size) {
    uint64_t *w = &l->has[side][i >> 6], bit = 1ull << (i & 63);
    l->size[side][i] = size;
    *w = size != 0 ? *w | bit : *w & ~bit;
}

/* Returns the slot it set, -1 if none. */
static int64_t ladder_set(struct ladder *l, int side, double price, float size) {
    if (!l->n && ladder_place(l, price)) return -1;
    int64_t i = tick_of(l, price) - l->base;
    if (i < 0 || i >= l->n) return -1;
    ladder_put(l, side, i, size);
    if (size > 0) {
        if (i < l->lo) l->lo = i;
        if (i > l->hi) l->hi = i;
    }
    int64_t *b = &l->best[side];
    if (side == ZQ_BID) {
        if (size > 0 && i > *b) *b = i;
        else if (size == 0 && i == *b) while (*b >= 0 && l->size[0][*b] == 0) --*b;
    } else {
        if (size > 0 && i < *b) *b = i;
        else if (size == 0 && i == *b) while (*b < l->n && l->size[1][*b] == 0) ++*b;
    }
    return i;
}

/* ---- colour: black, deep blue, blue, cyan, yellow, white, quiet to busy */

/* By liquidity over the reference, 0 to 1 in 4096 steps. The square root is in the table:
 * it lifts thin levels out of the black. */
#define SHADES 4096
static uint8_t lut[SHADES][3];

static void make_lut(void) {
    static const float stop[][4] = { { 0, 0, 0, 0 },        { .15f, 8, 16, 60 },    { .35f, 10, 70, 150 },
                                     { .55f, 0, 170, 190 }, { .78f, 235, 210, 60 }, { 1, 255, 255, 240 } };
    for (int i = 0; i < SHADES; i++) {
        float x = (int)(sqrtf(i / (float)(SHADES - 1)) * 255) / 255.f;
        int s = 0;
        while (x > stop[s + 1][0]) s++;
        float f = (x - stop[s][0]) / (stop[s + 1][0] - stop[s][0]);
        for (int c = 0; c < 3; c++) lut[i][c] = (uint8_t)(stop[s][c + 1] + f * (stop[s + 1][c + 1] - stop[s][c + 1]));
    }
}

/* scale = (SHADES - 1) / ref. Locals all round below: writes through a byte pointer could
 * change anything as far as the compiler knows, so fields would be reloaded every pixel. */
static inline const uint8_t *shade(float v, float scale) {
    float x = v * scale;
    x = x > 0 ? x : 0;                          /* written so they become min/max, not branches */
    x = x < SHADES - 1 ? x : SHADES - 1;
    return lut[(int)x];
}

static void color(struct heat *h, int64_t slot) {
    const float *c = h->cell + slot * h->hb;
    uint8_t *p = h->pix + slot * 3;
    size_t stride = (size_t)h->w * 3;
    float scale = (SHADES - 1) / h->ref;
    for (int r = 0, hb = h->hb; r < hb; r++, p += stride) memcpy(p, shade(c[r], scale), 3);
}

/* The column before, plus the rows that changed. Neighbours share cache lines, so the copy
 * is cheap where colouring every row isn't. */
static void color_from(struct heat *h, int64_t slot, int64_t prev) {
    size_t stride = (size_t)h->w * 3;
    uint8_t *pix = h->pix;
    int hb = h->hb, n = h->nchanged;
    const int *changed = h->changed;
    if (prev != slot) {
        const uint8_t *q = pix + prev * 3;
        uint8_t *p = pix + slot * 3;
        for (int r = 0; r < hb; r++) memcpy(p + r * stride, q + r * stride, 3);
    }
    const float *c = h->cell + slot * hb;
    float scale = (SHADES - 1) / h->ref;
    for (int i = 0; i < n; i++) memcpy(pix + changed[i] * stride + slot * 3, shade(c[changed[i]], scale), 3);
}

/* Columns s0..s1-1 at once, in 64x64 blocks: cells are stored down columns and pixels along
 * rows, and a block of each fits in the L1 cache. */
static void color_span(struct heat *h, int s0, int s1) {
    size_t stride = (size_t)h->w * 3;
    const float *cell = h->cell;
    uint8_t *pix = h->pix;
    int hb = h->hb;
    float scale = (SHADES - 1) / h->ref;
    for (int a = s0; a < s1; a += 64) {
        int b = a + 64 < s1 ? a + 64 : s1;
        for (int r0 = 0; r0 < hb; r0 += 64) {
            int r1 = r0 + 64 < hb ? r0 + 64 : hb;
            for (int s = a; s < b; s++) {
                const float *c = cell + (size_t)s * hb;
                uint8_t *p = pix + s * 3;
                for (int r = r0; r < r1; r++) memcpy(p + r * stride, shade(c[r], scale), 3);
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
    if (!lut[SHADES - 1][0]) make_lut();
    memset(h, 0, sizeof *h);
    h->book.tick = tick > 0 ? tick : 0.01;
    h->dt = 100000000;               /* 100 ms a column, Binance's pace */
    h->dp = h->book.tick;
    h->ref = 1;
    h->dot = 4;
    h->dirty[0] = h->dirty[1] = NOTHING;
    h->keep_lo = 1;
    h->keep_hi = 0;
    h->prev = -1;
    return 0;
}

static void free_view(struct heat *h) {
    free(h->cell);
    free(h->pix);
    free(h->comp);
    for (int s = 0; s < 2; s++) free(h->best_px[s]);
    free(h->slot_k);
    free(h->changed);
    free(h->is_changed);
}

static void free_checkpoint(struct checkpoint *c) {
    for (int s = 0; s < 2; s++) free(c->at[s]), free(c->size[s]);
    free(c->dots);
}

void heat_free(struct heat *h) {
    free_view(h);
    free(h->dots);
    for (int s = 0; s < 2; s++) free(h->book.size[s]), free(h->book.has[s]);
    for (size_t i = 0; i < h->ncp; i++) free_checkpoint(&h->cp[i]);
    free(h->cp);
}

/* No column to start from: the next one sums every row. */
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
    blank(h);
    return 0;
}

/* Prices are often exactly on the edge of a row: the bit extra keeps rounding from picking the
 * one before. */
static double row_at(double top, double dp, double price) { return floor((top - price) / dp + 1e-6); }

/* Ladder slot i changed: so did its row. Past a quarter of the rows, summing them all is
 * as quick. */
static void touch(struct heat *h, int64_t i) {
    if (h->prev < 0) return;
    int64_t d = h->row_b0 - 1 - i, r = d / h->row_m;
    if (d < 0 || r >= h->hb || h->is_changed[r]) return;
    if (h->nchanged >= h->hb / 4) { forget(h); return; }
    h->is_changed[r] = 1;
    h->changed[h->nchanged++] = (int)r;
}

/* Ladder slots b-m..b-1, 8 sums side by side so it vectorises. Both ways of making a column
 * use this, so they add in the same order and come out the same. */
static float row_sum(const struct ladder *l, int64_t b, int64_t m) {
    int64_t a = b - m, e = b < l->n ? b : l->n, i = a < 0 ? 0 : a;
    float acc[8] = { 0 };
    for (; i + 8 <= e; i += 8)
        for (int j = 0; j < 8; j++) acc[j] += l->size[0][i + j] + l->size[1][i + j];
    float sum = 0;
    for (; i < e; i++) sum += l->size[0][i] + l->size[1][i];
    for (int j = 0; j < 8; j++) sum += acc[j];
    return sum;
}

/* Column k becomes the book as it is now: every row sums the levels in its price range. */
static void raster(struct heat *h, int64_t k) {
    int64_t slot = k % h->w;
    float *col = h->cell + slot * h->hb;
    h->slot_k[slot] = k;
    mark(h, k, k);
    const struct ladder *l = &h->book;
    h->best_px[0][slot] = h->best_px[1][slot] = NAN;
    if (!l->n) {
        memset(col, 0, (size_t)h->hb * sizeof *col);
        color(h, slot);
        forget(h);
        return;
    }
    int64_t m = llround(h->dp / l->tick), prev = h->prev;
    int whole = m >= 1 && fabs(m * l->tick - h->dp) < l->tick * 1e-6, incremental = 0;
    if (whole) {
        /* each row is m whole ticks */
        int64_t b0 = llround(h->top / l->tick) - l->base;
        if (prev >= 0 && h->row_m == m && h->row_b0 == b0) {
            if (prev != slot) memcpy(col, h->cell + prev * h->hb, (size_t)h->hb * sizeof *col);
            for (int i = 0; i < h->nchanged; i++) col[h->changed[i]] = row_sum(l, b0 - h->changed[i] * m, m);
            incremental = 1;
        } else {
            for (int r = 0; r < h->hb; r++) col[r] = row_sum(l, b0 - r * m, m);
        }
        h->row_b0 = b0;
        h->row_m = m;
    } else for (int r = 0; r < h->hb; r++) {   /* zoomed in past a tick a row */
        double hi = h->top - r * h->dp, lo = hi - h->dp;
        int64_t a = (int64_t)ceil(lo / l->tick - 1e-9) - l->base, b = (int64_t)ceil(hi / l->tick - 1e-9) - l->base;
        if (a >= b) a = llround((lo + hi) / 2 / l->tick) - l->base, b = a + 1;
        if (a < 0) a = 0;
        if (b > l->n) b = l->n;
        float sum = 0;
        for (int64_t i = a; i < b; i++) sum += l->size[0][i] + l->size[1][i];
        col[r] = sum;
    }
    if (l->best[0] >= 0) h->best_px[0][slot] = (l->best[0] + l->base) * l->tick;
    if (l->best[1] < l->n) h->best_px[1][slot] = (l->best[1] + l->base) * l->tick;
    if (!h->bulk) {                             /* a rebuild colours them all at the end */
        if (incremental) color_from(h, slot, prev);
        else color(h, slot);
    }
    forget(h);
    if (whole) h->prev = slot;  /* the next column starts from this one */
}

/* The columns before k are done: they get the book as it is. Columns before `from` would
 * scroll off before anyone sees them, and the ones in keep_lo..keep_hi are right already. */
static void advance_to(struct heat *h, int64_t k, int64_t from) {
    if (k <= h->k) return;
    if (k - h->k > h->w) h->k = k - h->w;
    for (; h->k < k; h->k++)
        if (h->k >= from && !(h->k >= h->keep_lo && h->k <= h->keep_hi && h->slot_k[h->k % h->w] == h->k))
            raster(h, h->k);
}

/* Room for one more. 0: out of memory. */
static int dot_room(struct heat *h) {
    if (h->ndots < h->dots_cap) return 1;
    size_t keep = 0;                            /* first drop what scrolled off */
    for (size_t i = 0; i < h->ndots; i++)
        if (h->dots[i].col > h->k - h->w - reach(h)) h->dots[keep++] = h->dots[i];
    h->ndots = keep;
    if (h->ndots > h->dots_cap / 2 || !h->dots_cap) {
        size_t cap = h->dots_cap ? h->dots_cap * 2 : 4096;
        struct dot *n = realloc(h->dots, cap * sizeof *n);
        if (!n) return h->ndots < h->dots_cap;
        h->dots = n;
        h->dots_cap = cap;
    }
    return 1;
}

static void add_dot(struct heat *h, int64_t col, const struct zq_event *e) {
    float buy = zq_side(e) == ZQ_BID ? (float)e->size : 0, sell = (float)e->size - buy;
    int drawn = col >= h->keep_lo && col <= h->keep_hi;     /* going back over it: it's on screen already */
    for (size_t i = h->ndots; i-- && h->dots[i].col == col;)
        if (h->dots[i].price == e->price) {
            h->dots[i].buy += buy;
            h->dots[i].sell += sell;
            int r = (int)ceilf(dot_radius(h->dot, &h->dots[i]) + 1);
            if (!drawn) mark(h, col - r, col + r);
            return;
        }
    if (!dot_room(h)) return;
    float scale = (float)(h->trade_avg > 0 ? h->trade_avg : e->size);
    h->dots[h->ndots] = (struct dot){ col, e->price, buy, sell, scale };
    int r = (int)ceilf(dot_radius(h->dot, &h->dots[h->ndots++]) + 1);
    if (!drawn) mark(h, col - r, col + r);
    h->trade_avg += (e->size - h->trade_avg) * 0.01;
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
    c->trade_avg = h->trade_avg;
    for (int s = 0; s < 2 && l->n; s++) {
        size_t n = 0;
        for (int64_t w = l->lo >> 6; w <= l->hi >> 6; w++)
            if (l->has[s][w]) n += (size_t)__builtin_popcountll(l->has[s][w]);
        c->at[s] = malloc((n ? n : 1) * sizeof(int32_t));
        c->size[s] = malloc((n ? n : 1) * sizeof(float));
        if (!c->at[s] || !c->size[s]) return;
        for (int64_t w = l->lo >> 6; w <= l->hi >> 6; w++)
            for (uint64_t b = l->has[s][w]; b; b &= b - 1) {
                int64_t i = w * 64 + __builtin_ctzll(b);
                c->at[s][c->n[s]] = (int32_t)i;
                c->size[s][c->n[s]++] = l->size[s][i];
            }
    }
    size_t d = h->ndots;
    while (d && h->dots[d - 1].col == h->clock / h->dt) d--;
    if (d < h->ndots && (c->dots = malloc((h->ndots - d) * sizeof *c->dots))) {
        c->ndots = h->ndots - d;
        memcpy(c->dots, h->dots + d, c->ndots * sizeof *c->dots);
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
    h->trade_avg = c->trade_avg;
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
    return n;
}

void heat_cut(struct heat *h, size_t n) {
    while (h->ncp && h->cp[h->ncp - 1].cursor > n) free_checkpoint(&h->cp[--h->ncp]);
}

/* ---- moving through time */

/* Apply events up to column `end`, then make that the newest column. 1 if anything changed. */
static int apply(struct heat *h, const struct tape *t, size_t n, int64_t end, int64_t from) {
    size_t start = h->cursor;
    int64_t k0 = h->k;
    for (; h->cursor < n; h->cursor++) {
        if (h->cursor % CHECKPOINT == 0) checkpoint(h);
        const struct zq_event *e = &t->ev[h->cursor];
        int64_t clock = e->ts > h->clock ? e->ts : h->clock, k = clock / h->dt;
        if (k > end) break;
        h->clock = clock;
        advance_to(h, k, from);
        int a = zq_action(e);
        if (a == ZQ_R) ladder_clear(&h->book), forget(h);
        else if (a == ZQ_A || a == ZQ_M || a == ZQ_C) {
            int64_t i = ladder_set(&h->book, zq_side(e), e->price, a == ZQ_C ? 0 : (float)e->size);
            if (i >= 0) touch(h, i);
        } else if (a == ZQ_T) add_dot(h, k, e);
    }
    advance_to(h, end, from);
    if (h->cursor == start && h->k == k0) return 0;
    raster(h, h->k);                           /* the newest one, so far */
    return 1;
}

/* Back from the last checkpoint before the first column on screen (and the dots that reach
 * into it). Columns in keep_lo..keep_hi stay as they are. */
static void replay(struct heat *h, const struct tape *t, size_t n, int64_t end) {
    int64_t first = end - h->w + 1, last = h->keep_lo <= h->keep_hi ? h->keep_lo - 1 : end;
    size_t stride = (size_t)h->w * 3;
    forget(h);
    mark(h, first, last + 1);                   /* the next one's best bid and ask join up with it */
    if (last < end) mark(h, end - reach(h), end);   /* dots after `end` reached into these */
    size_t i = h->ncp;
    while (i > 0 && h->cp[i - 1].clock / h->dt >= first - reach(h)) i--;
    if (!i && h->ncp && !h->cp[0].cursor) i = 1;        /* the tape lost its start: this is it now */
    if (i > 0) {
        restore(h, &h->cp[i - 1]);
    } else {                                    /* nothing that early: from the start */
        ladder_clear(&h->book);
        forget(h);
        h->cursor = 0;
        h->clock = 0;
        h->trade_avg = 0;
    }
    int64_t from_col = h->clock / h->dt;        /* dots from here on get made again */
    size_t lo = 0, hi = h->ndots;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (h->dots[m].col < from_col) lo = m + 1;
        else hi = m;
    }
    h->ndots = lo;
    if (i > 0)                                  /* with another dt they were in another column: skip */
        for (size_t d = 0; d < h->cp[i - 1].ndots; d++)
            if (h->cp[i - 1].dots[d].col == from_col && dot_room(h)) h->dots[h->ndots++] = h->cp[i - 1].dots[d];
    if (h->clock > 0) h->k = from_col;          /* the columns from here on get drawn again */
    else h->k = h->cursor < n ? t->ev[h->cursor].ts / h->dt : end;
    if (h->k > end) h->k = end;
    /* Every column from h->k on gets drawn. The ones before it on screen, and not kept, have
     * no data: they start empty. */
    for (int64_t k = first < 0 ? 0 : first, stop = last < h->k - 1 ? last : h->k - 1; k <= stop; k++) {
        int64_t s = k % h->w;
        h->slot_k[s] = INT64_MIN;
        h->best_px[0][s] = h->best_px[1][s] = NAN;
        memset(h->cell + s * h->hb, 0, (size_t)h->hb * sizeof *h->cell);
        for (int r = 0; r < h->hb; r++) memset(h->pix + r * stride + s * 3, 0, 3);
    }
    apply(h, t, n, end, first);
    raster(h, h->k);
    h->keep_lo = 1;
    h->keep_hi = 0;
}

int heat_goto(struct heat *h, const struct tape *t, size_t n, int64_t end) {
    if (end >= h->k) return apply(h, t, n, end, end - h->w + 1);
    h->keep_lo = h->k - h->w + 1;               /* going back: what's still on screen is right */
    h->keep_hi = end;
    replay(h, t, n, end);
    return 1;
}

void heat_rebuild(struct heat *h, const struct tape *t, size_t n, int64_t end) {
    double tick = h->book.tick, was = h->ref_dp > tick ? h->ref_dp : tick, is = h->dp > tick ? h->dp : tick;
    if (h->ref_dp > 0) h->ref *= (float)(is / was);    /* zoomed: so the scale doesn't jump */
    h->ref_dp = h->dp;
    blank(h);
    h->ndots = 0;           /* their columns may be another size now; replay makes the ones on screen */
    h->bulk = 1;
    replay(h, t, n, end);
    h->bulk = 0;
    float ref = heat_sample_ref(h);             /* the colour scale first, so it's coloured once */
    if (ref > 0 && fabsf(ref / h->ref - 1) >= 0.3f) h->ref = ref, h->ref_dp = h->dp;
    color_all(h);
}

void heat_center(struct heat *h, double price) {
    h->top = ceil((price + 0.5 * h->hb * h->dp) / h->book.tick) * h->book.tick;
    h->view = (h->hb - h->h) / 2;
    forget(h);
}

double heat_mid(const struct heat *h) {
    const struct ladder *l = &h->book;
    if (!l->n || l->best[0] < 0 || l->best[1] >= l->n) return NAN;
    return (l->best[0] + l->best[1] + 2 * l->base) * l->tick / 2;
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

float heat_level_at(const struct heat *h, int64_t k, int *row, int near, int *side) {
    int64_t s = k % h->w;
    if (k < 0 || h->slot_k[s] != k) return 0;
    float most = 0;
    int at = *row;
    for (int r = *row - near < 0 ? 0 : *row - near; r <= *row + near && r < h->hb; r++)
        if (h->cell[s * h->hb + r] > most) most = h->cell[s * h->hb + r], at = r;
    double price = h->top - (at + .5) * h->dp, bid = h->best_px[0][s], ask = h->best_px[1][s];
    *side = isnan(bid) || (!isnan(ask) && price > (bid + ask) / 2) ? ZQ_ASK : ZQ_BID;
    *row = at;
    return most;
}

const struct dot *heat_dot_at(const struct heat *h, int64_t k, int row) {
    for (size_t i = h->ndots; i--;) {           /* the last one is drawn on top */
        const struct dot *d = &h->dots[i];
        if (d->col < k - reach(h)) break;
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
        float v = h->cell[slot * h->hb + row];
        if (v > 0) sample[n++] = v;
    }
    if (!n) return h->ref;
    qsort(sample, n, sizeof *sample, cmp_float);
    return sample[n * 995 / 1000];
}

int heat_set_ref(struct heat *h, float ref) {
    if (ref <= 0 || fabsf(ref / h->ref - 1) < 0.3f) return 0;
    h->ref = ref;
    h->ref_dp = h->dp;
    color_all(h);
    h->all_dirty = 1;
    return 1;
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

/* The rows of a best bid or ask at px, joined to where it was a column before (NAN: nowhere).
 * Either can be off the picture: the line then runs off its edge. 0: none of it shows. */
static int line_rows(double top, double dp, int rows, double was, double px, int *r0, int *r1) {
    if (isnan(px)) return 0;
    double b = row_at(top, dp, px), a = isnan(was) ? b : row_at(top, dp, was);
    double lo = fmax(fmin(a, b), 0), hi = fmin(fmax(a, b), rows - 1);
    if (lo > hi) return 0;
    *r0 = (int)lo;
    *r1 = (int)hi;
    return 1;
}

/* Best bid and ask, and the trades, over column k: its heatmap is in comp already. */
static void overlay(struct heat *h, int64_t k) {
    int64_t slot = k % h->w;
    size_t stride = (size_t)h->w * 3;
    uint8_t *col = h->comp + slot * 3;
    if (h->slot_k[slot] == k) {
        int64_t ps = (k - 1) % h->w;
        int prev_ok = k >= 1 && h->slot_k[ps] == k - 1;
        for (int s = 0; s < 2; s++) {                  /* best bid and ask, joined to the column before */
            int r0, r1;
            if (!line_rows(h->top, h->dp, h->hb, prev_ok ? h->best_px[s][ps] : NAN, h->best_px[s][slot], &r0, &r1)) continue;
            for (int r = r0; r <= r1; r++) memcpy(col + r * stride, LINE[s], 3);
        }
    }
    int64_t from = k - reach(h);
    size_t lo = 0, hi = h->ndots;                      /* dots are in column order */
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (h->dots[m].col < from) lo = m + 1;
        else hi = m;
    }
    for (size_t i = lo; i < h->ndots && h->dots[i].col <= k + reach(h); i++) {
        const struct dot *d = &h->dots[i];
        dot_column(d, dot_radius(h->dot, d), (int)(k - d->col), (int)row_at(h->top, h->dp, d->price), h->hb, col, stride,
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
        if (h->dots[i].col > h->k - h->w - reach(h) && h->dots[i].col <= h->k) m->dots[m->n++] = h->dots[i];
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

/* Best bid or ask s in column x. NAN: there's none, or it's not ours to draw. */
static double best_at(const struct marks *m, const struct marks *but, const struct cam *c, int w, int s, int x) {
    double t = c->right - (w - x - .5) * c->dt;
    if (!covers(m, t) || covers(but, t)) return NAN;
    return m->best[s][(int64_t)(t / (double)m->dt) - (m->k - m->w + 1)];
}

void marks_draw(const struct marks *m, const struct marks *but, const struct cam *c, int w, int h, int x0, int tw,
                uint8_t *px, int *lo, int *hi) {
    if (!m->w) return;
    size_t stride = (size_t)tw * 4;
    for (int s = 0; s < 2; s++) {
        const uint8_t line[4] = { LINE[s][0], LINE[s][1], LINE[s][2], 255 };
        double was = best_at(m, but, c, w, s, x0 - 1);
        for (int x = 0; x < tw; x++) {
            double at = best_at(m, but, c, w, s, x0 + x);
            int r0, r1;
            if (line_rows(c->top, c->dp, h, was, at, &r0, &r1)) {
                for (int r = r0; r <= r1; r++) memcpy(px + r * stride + x * 4, line, 4);
                if (r0 < *lo) *lo = r0;
                if (r1 > *hi) *hi = r1;
            }
            was = at;
        }
    }
    /* the dots that reach into it, in the order they came */
    int far = (int)ceilf(m->dot * 4 + 1);
    double from = c->right - (w - x0 + far + 1) * c->dt;
    size_t a = 0, b = m->n;
    while (a < b) {
        size_t mid = (a + b) / 2;
        if ((double)m->dots[mid].col * (double)m->dt < from) a = mid + 1;
        else b = mid;
    }
    for (; a < m->n; a++) {
        const struct dot *d = &m->dots[a];
        double t = ((double)d->col + .5) * (double)m->dt;
        int x = (int)floor(w - (c->right - t) / c->dt) - x0;
        if (x > tw + far) break;
        if (covers(but, t)) continue;
        float r = dot_radius(m->dot, d);
        int R = (int)ceilf(r + 1), Y = (int)row_at(c->top, c->dp, d->price);
        if (Y + R < 0 || Y - R >= h || x + R < 0 || x - R >= tw) continue;
        for (int i = x - R < 0 ? 0 : x - R; i <= x + R && i < tw; i++)
            dot_column(d, r, i - x, Y, h, px + i * 4, stride, blend4);
        if (Y - R < *lo) *lo = Y - R < 0 ? 0 : Y - R;
        if (Y + R > *hi) *hi = Y + R >= h ? h - 1 : Y + R;
    }
}
