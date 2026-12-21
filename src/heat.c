#include "heat.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

int tape_add(struct tape *t, const struct zq_event *ev, size_t n) {
    if (t->n + n > t->cap) {
        size_t cap = t->cap ? t->cap : 1 << 16;
        while (cap < t->n + n) cap *= 2;
        struct zq_event *e = realloc(t->own, cap * sizeof *e);
        if (!e) return -1;
        t->own = e;
        t->ev = e;
        t->cap = cap;
    }
    memcpy(t->own + t->n, ev, n * sizeof *ev);
    t->n += n;
    return 0;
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
        if (!(l->size[s] = calloc((size_t)n, sizeof(float)))) return -1;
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
    if (l->lo <= l->hi)
        for (int s = 0; s < 2; s++) memset(l->size[s] + l->lo, 0, (size_t)(l->hi - l->lo + 1) * sizeof(float));
    l->best[0] = -1;
    l->best[1] = l->n;
    l->lo = l->n;
    l->hi = -1;
}

static void ladder_set(struct ladder *l, int side, double price, float size) {
    if (!l->n && ladder_place(l, price)) return;
    int64_t i = tick_of(l, price) - l->base;
    if (i < 0 || i >= l->n) return;
    l->size[side][i] = size;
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
}

/* ---- colour: black, deep blue, blue, cyan, yellow, white, quiet to busy */

static uint8_t lut[256][3];

static void make_lut(void) {
    static const float stop[][4] = { { 0, 0, 0, 0 },        { .15f, 8, 16, 60 },    { .35f, 10, 70, 150 },
                                     { .55f, 0, 170, 190 }, { .78f, 235, 210, 60 }, { 1, 255, 255, 240 } };
    for (int i = 0, s = 0; i < 256; i++) {
        float x = i / 255.f;
        while (x > stop[s + 1][0]) s++;
        float f = (x - stop[s][0]) / (stop[s + 1][0] - stop[s][0]);
        for (int c = 0; c < 3; c++) lut[i][c] = (uint8_t)(stop[s][c + 1] + f * (stop[s + 1][c + 1] - stop[s][c + 1]));
    }
}

static void color(struct heat *h, int64_t slot) {
    const float *c = h->cell + slot * h->hb;
    uint8_t *p = h->pix + slot * 3;
    size_t stride = (size_t)h->w * 3;
    float inv = 1 / h->ref;
    for (int r = 0; r < h->hb; r++, p += stride) {
        float v = c[r] * inv;
        const uint8_t *k = lut[v <= 0 ? 0 : v >= 1 ? 255 : (int)(sqrtf(v) * 255)];
        p[0] = k[0], p[1] = k[1], p[2] = k[2];
    }
}

/* ---- the heatmap */

int heat_init(struct heat *h, double tick) {
    if (!lut[255][0]) make_lut();
    memset(h, 0, sizeof *h);
    h->book.tick = tick > 0 ? tick : 0.01;
    h->dt = 100000000;               /* 100 ms a column, Binance's pace */
    h->dp = h->book.tick;
    h->ref = 1;
    h->dot = 4;
    h->dirty_lo = INT64_MAX;
    h->dirty_hi = INT64_MIN;
    h->keep_lo = 1;
    h->keep_hi = 0;
    return 0;
}

static void free_view(struct heat *h) {
    free(h->cell);
    free(h->pix);
    free(h->comp);
    for (int s = 0; s < 2; s++) free(h->best_row[s]), free(h->best_px[s]);
    free(h->slot_k);
}

void heat_free(struct heat *h) {
    free_view(h);
    free(h->dots);
    free(h->book.size[0]);
    free(h->book.size[1]);
    for (size_t i = 0; i < h->ncp; i++)
        for (int s = 0; s < 2; s++) free(h->cp[i].at[s]), free(h->cp[i].size[s]);
    free(h->cp);
}

static void blank(struct heat *h) {
    memset(h->cell, 0, (size_t)h->w * h->hb * sizeof *h->cell);
    memset(h->pix, 0, (size_t)h->w * h->hb * 3);
    for (int i = 0; i < h->w; i++) {
        h->slot_k[i] = INT64_MIN;
        h->best_row[0][i] = h->best_row[1][i] = -1;
        h->best_px[0][i] = h->best_px[1][i] = NAN;
    }
    h->all_dirty = 1;
}

static void mark(struct heat *h, int64_t a, int64_t b) {
    if (a < h->dirty_lo) h->dirty_lo = a;
    if (b > h->dirty_hi) h->dirty_hi = b;
}

/* Trade dots: sized by the cube root of the size, against the average trade when it happened. */
static float dot_radius(const struct heat *h, const struct dot *d) {
    float r = h->dot * cbrtf((d->buy + d->sell) / d->scale) * .5f;
    return r < h->dot * .6f ? h->dot * .6f : r > h->dot * 4 ? h->dot * 4 : r;
}

/* how far any dot can reach from its column */
static int reach(const struct heat *h) { return (int)ceilf(h->dot * 4 + 1); }

int heat_resize(struct heat *h, int w, int rows) {
    free_view(h);
    h->w = w;
    h->h = rows;
    h->hb = rows * 3;
    h->view = rows;
    h->cell = malloc((size_t)w * h->hb * sizeof *h->cell);
    h->pix = malloc((size_t)w * h->hb * 3);
    h->comp = calloc((size_t)w * h->hb, 3);
    for (int s = 0; s < 2; s++) {
        h->best_row[s] = malloc((size_t)w * sizeof(int16_t));
        h->best_px[s] = malloc((size_t)w * sizeof(double));
    }
    h->slot_k = malloc((size_t)w * sizeof(int64_t));
    if (!h->cell || !h->pix || !h->comp || !h->best_row[0] || !h->best_row[1] || !h->best_px[0] || !h->best_px[1] ||
        !h->slot_k)
        return -1;
    blank(h);
    return 0;
}

static int row_of(const struct heat *h, double price) {
    double r = (h->top - price) / h->dp;
    return r >= 0 && r < h->hb ? (int)r : -1;
}

/* Column k becomes the book as it is now: every row sums the levels in its price range. */
static void raster(struct heat *h, int64_t k) {
    int64_t slot = k % h->w;
    float *col = h->cell + slot * h->hb;
    h->slot_k[slot] = k;
    mark(h, k, k);
    const struct ladder *l = &h->book;
    for (int s = 0; s < 2; s++) h->best_row[s][slot] = -1, h->best_px[s][slot] = NAN;
    if (!l->n) {
        memset(col, 0, (size_t)h->hb * sizeof *col);
        color(h, slot);
        return;
    }
    int64_t m = llround(h->dp / l->tick);
    if (m >= 1 && fabs(m * l->tick - h->dp) < l->tick * 1e-6) {
        /* each row is m whole ticks: walk down the ladder once, 8 sums side by side so it
         * vectorises */
        int64_t b = llround(h->top / l->tick) - l->base;
        for (int r = 0; r < h->hb; r++, b -= m) {
            int64_t a = b - m, e = b < l->n ? b : l->n, i = a < 0 ? 0 : a;
            float acc[8] = { 0 };
            for (; i + 8 <= e; i += 8)
                for (int j = 0; j < 8; j++) acc[j] += l->size[0][i + j] + l->size[1][i + j];
            float sum = 0;
            for (; i < e; i++) sum += l->size[0][i] + l->size[1][i];
            for (int j = 0; j < 8; j++) sum += acc[j];
            col[r] = sum;
        }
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
    if (l->best[0] >= 0) {
        h->best_px[0][slot] = (l->best[0] + l->base) * l->tick;
        h->best_row[0][slot] = (int16_t)row_of(h, h->best_px[0][slot]);
    }
    if (l->best[1] < l->n) {
        h->best_px[1][slot] = (l->best[1] + l->base) * l->tick;
        h->best_row[1][slot] = (int16_t)row_of(h, h->best_px[1][slot]);
    }
    color(h, slot);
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

static void add_dot(struct heat *h, int64_t col, const struct zq_event *e) {
    float buy = zq_side(e) == ZQ_BID ? (float)e->size : 0, sell = (float)e->size - buy;
    for (size_t i = h->ndots; i-- && h->dots[i].col == col;)
        if (h->dots[i].price == e->price) {
            h->dots[i].buy += buy;
            h->dots[i].sell += sell;
            int r = (int)ceilf(dot_radius(h, &h->dots[i]) + 1);
            mark(h, col - r, col + r);
            return;
        }
    if (h->ndots == h->dots_cap) {
        size_t keep = 0;                 /* first drop what scrolled off */
        for (size_t i = 0; i < h->ndots; i++)
            if (h->dots[i].col > h->k - h->w - reach(h)) h->dots[keep++] = h->dots[i];
        h->ndots = keep;
        if (h->ndots > h->dots_cap / 2 || !h->dots_cap) {
            size_t cap = h->dots_cap ? h->dots_cap * 2 : 4096;
            struct dot *n = realloc(h->dots, cap * sizeof *n);
            if (!n) return;
            h->dots = n;
            h->dots_cap = cap;
        }
    }
    float scale = (float)(h->trade_avg > 0 ? h->trade_avg : e->size);
    h->dots[h->ndots] = (struct dot){ col, e->price, buy, sell, scale };
    int r = (int)ceilf(dot_radius(h, &h->dots[h->ndots++]) + 1);
    mark(h, col - r, col + r);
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
        for (int64_t i = l->lo; i <= l->hi; i++) n += l->size[s][i] != 0;
        c->at[s] = malloc((n ? n : 1) * sizeof(int32_t));
        c->size[s] = malloc((n ? n : 1) * sizeof(float));
        if (!c->at[s] || !c->size[s]) return;
        for (int64_t i = l->lo; i <= l->hi; i++)
            if (l->size[s][i] != 0) c->at[s][c->n[s]] = (int32_t)i, c->size[s][c->n[s]++] = l->size[s][i];
    }
    h->ncp++;
}

static void restore(struct heat *h, const struct checkpoint *c) {
    struct ladder *l = &h->book;
    ladder_clear(l);
    for (int s = 0; s < 2; s++)
        for (size_t i = 0; i < c->n[s]; i++) {
            int64_t at = c->at[s][i];
            l->size[s][at] = c->size[s][i];
            if (at < l->lo) l->lo = at;
            if (at > l->hi) l->hi = at;
            if (s == 0 && at > l->best[0]) l->best[0] = at;
            if (s == 1 && at < l->best[1]) l->best[1] = at;
        }
    h->cursor = c->cursor;
    h->clock = c->clock;
    h->trade_avg = c->trade_avg;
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
        if (a == ZQ_R) ladder_clear(&h->book);
        else if (a == ZQ_A || a == ZQ_M) ladder_set(&h->book, zq_side(e), e->price, (float)e->size);
        else if (a == ZQ_C) ladder_set(&h->book, zq_side(e), e->price, 0);
        else if (a == ZQ_T) add_dot(h, k, e);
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
    for (int64_t k = first; k <= last; k++) {   /* columns not kept start empty: some get no data */
        if (k < 0) continue;
        int64_t s = k % h->w;
        h->slot_k[s] = INT64_MIN;
        h->best_row[0][s] = h->best_row[1][s] = -1;
        h->best_px[0][s] = h->best_px[1][s] = NAN;
        memset(h->cell + s * h->hb, 0, (size_t)h->hb * sizeof *h->cell);
        for (int r = 0; r < h->hb; r++) memset(h->pix + r * stride + s * 3, 0, 3);
    }
    mark(h, first, last);
    size_t i = h->ncp;
    while (i > 0 && h->cp[i - 1].clock / h->dt >= first - reach(h)) i--;
    if (i > 0) {
        restore(h, &h->cp[i - 1]);
    } else {                                    /* nothing that early: from the start */
        ladder_clear(&h->book);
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
    if (h->clock > 0) h->k = from_col;          /* the columns from here on get drawn again */
    else h->k = h->cursor < n ? t->ev[h->cursor].ts / h->dt : end;
    if (h->k > end) h->k = end;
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
    blank(h);
    h->ndots = 0;           /* their columns may be another size now; replay makes the ones on screen */
    replay(h, t, n, end);
}

void heat_center(struct heat *h, double price) {
    h->top = ceil((price + 0.5 * h->hb * h->dp) / h->book.tick) * h->book.tick;
    h->view = (h->hb - h->h) / 2;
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
    for (int64_t s = 0; s < h->w; s++) color(h, s);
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

/* The part of a trade's pie that falls in column k: green for the share bought aggressively,
 * red for sold, clockwise from the top. Which side of the split a pixel is on is a cross
 * product, no angles. */
static void dot_column(struct heat *h, const struct dot *d, int64_t k, uint8_t *col) {
    float total = d->buy + d->sell, r = dot_radius(h, d);
    int dx = (int)(k - d->col);
    if (abs(dx) > r + 1) return;
    int Y = (int)((h->top - d->price) / h->dp), R = (int)ceilf(r + 1);
    float bought = d->buy / total, a = bought * 6.2831853f, sx = sinf(a), sy = -cosf(a);
    float in2 = (r - .5f) * (r - .5f), out2 = (r + .5f) * (r + .5f);
    float ring2 = r >= 2.5f ? (r - 1) * (r - 1) : out2;         /* a 1 px dark rim, if there's room */
    size_t stride = (size_t)h->w * 3;
    for (int dy = -R; dy <= R; dy++) {
        float d2 = (float)(dx * dx + dy * dy);
        if (d2 >= out2 || Y + dy < 0 || Y + dy >= h->hb) continue;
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
        blend(col + (size_t)(Y + dy) * stride, d2 > ring2 ? edge : c, cover * .9f);
    }
}

static void compose(struct heat *h, int64_t k) {
    int64_t slot = k % h->w;
    size_t stride = (size_t)h->w * 3;
    uint8_t *col = h->comp + slot * 3;
    const uint8_t *src = h->pix + slot * 3;
    int have = h->slot_k[slot] == k;
    for (int r = 0; r < h->hb; r++) {
        uint8_t *p = col + r * stride;
        if (have) memcpy(p, src + r * stride, 3);
        else p[0] = p[1] = p[2] = 0;
    }
    if (have) {
        int64_t ps = (k - 1) % h->w;
        int prev_ok = k >= 1 && h->slot_k[ps] == k - 1;
        for (int s = 0; s < 2; s++) {                  /* best bid and ask, joined to the column before */
            int b = h->best_row[s][slot], a = prev_ok ? h->best_row[s][ps] : -1;
            if (b < 0) continue;
            int lo = a < 0 || b < a ? b : a, hi = a > b ? a : b;
            for (int r = lo; r <= hi; r++) memcpy(col + r * stride, LINE[s], 3);
        }
    }
    int64_t from = k - reach(h);
    size_t lo = 0, hi = h->ndots;                      /* dots are in column order */
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (h->dots[m].col < from) lo = m + 1;
        else hi = m;
    }
    for (size_t i = lo; i < h->ndots && h->dots[i].col <= k + reach(h); i++) dot_column(h, &h->dots[i], k, col);
}

int heat_compose(struct heat *h, int64_t *lo, int64_t *hi) {
    int64_t first = h->k - h->w + 1;
    if (first < 0) first = 0;
    int all = h->all_dirty;
    int64_t a = all ? first : h->dirty_lo > first ? h->dirty_lo : first, b = all || h->dirty_hi > h->k ? h->k : h->dirty_hi;
    if (all) memset(h->comp, 0, (size_t)h->w * h->hb * 3);
    h->all_dirty = 0;
    h->dirty_lo = INT64_MAX;
    h->dirty_hi = INT64_MIN;
    if (a > b) return all ? 2 : 0;
    for (int64_t k = a; k <= b; k++) compose(h, k);
    *lo = a;
    *hi = b;
    return all ? 2 : 1;
}
