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
    return 0;
}

static void ladder_clear(struct ladder *l) {
    if (!l->n) return;
    for (int s = 0; s < 2; s++) memset(l->size[s], 0, (size_t)l->n * sizeof(float));
    l->best[0] = -1;
    l->best[1] = l->n;
}

static void ladder_set(struct ladder *l, int side, double price, float size) {
    if (!l->n && ladder_place(l, price)) return;
    int64_t i = tick_of(l, price) - l->base;
    if (i < 0 || i >= l->n) return;
    l->size[side][i] = size;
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
    return 0;
}

void heat_free(struct heat *h) {
    free(h->cell);
    free(h->pix);
    free(h->best_row[0]);
    free(h->best_row[1]);
    free(h->slot_k);
    free(h->dots);
    free(h->book.size[0]);
    free(h->book.size[1]);
}

static void blank(struct heat *h) {
    memset(h->cell, 0, (size_t)h->w * h->hb * sizeof *h->cell);
    memset(h->pix, 0, (size_t)h->w * h->hb * 3);
    for (int i = 0; i < h->w; i++) h->slot_k[i] = INT64_MIN, h->best_row[0][i] = h->best_row[1][i] = -1;
}

int heat_resize(struct heat *h, int w, int rows) {
    free(h->cell);
    free(h->pix);
    free(h->best_row[0]);
    free(h->best_row[1]);
    free(h->slot_k);
    h->w = w;
    h->h = rows;
    h->hb = rows * 3;
    h->view = rows;
    h->cell = malloc((size_t)w * h->hb * sizeof *h->cell);
    h->pix = malloc((size_t)w * h->hb * 3);
    h->best_row[0] = malloc((size_t)w * sizeof(int16_t));
    h->best_row[1] = malloc((size_t)w * sizeof(int16_t));
    h->slot_k = malloc((size_t)w * sizeof(int64_t));
    if (!h->cell || !h->pix || !h->best_row[0] || !h->best_row[1] || !h->slot_k) return -1;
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
    const struct ladder *l = &h->book;
    if (!l->n) {
        memset(col, 0, (size_t)h->hb * sizeof *col);
        h->best_row[0][slot] = h->best_row[1][slot] = -1;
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
        if (a >= b) a = llround((lo + hi) / 2 / l->tick) - l->base, b = a + 1;   /* zoomed past one tick a row */
        if (a < 0) a = 0;
        if (b > l->n) b = l->n;
        float sum = 0;
        for (int64_t i = a; i < b; i++) sum += l->size[0][i] + l->size[1][i];
        col[r] = sum;
    }
    h->best_row[0][slot] = (int16_t)(l->best[0] >= 0 ? row_of(h, (l->best[0] + l->base) * l->tick) : -1);
    h->best_row[1][slot] = (int16_t)(l->best[1] < l->n ? row_of(h, (l->best[1] + l->base) * l->tick) : -1);
    color(h, slot);
}

/* The columns before k are done: they get the book as it is. Columns before `from` would
 * scroll off before anyone sees them, so they're skipped. */
static void advance_to(struct heat *h, int64_t k, int64_t from) {
    if (k <= h->k) return;
    if (k - h->k > h->w) h->k = k - h->w;
    for (; h->k < k; h->k++)
        if (h->k >= from) raster(h, h->k);
}

static void add_dot(struct heat *h, int64_t col, const struct zq_event *e) {
    float buy = zq_side(e) == ZQ_BID ? (float)e->size : 0, sell = (float)e->size - buy;
    for (size_t i = h->ndots; i-- && h->dots[i].col == col;)
        if (h->dots[i].price == e->price) {
            h->dots[i].buy += buy;
            h->dots[i].sell += sell;
            return;
        }
    if (h->ndots == h->dots_cap) {
        size_t keep = 0;                 /* first drop what scrolled off */
        for (size_t i = 0; i < h->ndots; i++)
            if (h->dots[i].col > h->k - h->w) h->dots[keep++] = h->dots[i];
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
    h->dots[h->ndots++] = (struct dot){ col, e->price, buy, sell, scale };
    h->trade_avg += (e->size - h->trade_avg) * 0.01;
}

static void apply(struct heat *h, const struct tape *t, size_t upto, int64_t from) {
    for (; h->cursor < upto; h->cursor++) {
        const struct zq_event *e = &t->ev[h->cursor];
        if (e->ts > h->clock) h->clock = e->ts;
        int64_t k = h->clock / h->dt;
        advance_to(h, k, from);
        int a = zq_action(e);
        if (a == ZQ_R) ladder_clear(&h->book);
        else if (a == ZQ_A || a == ZQ_M) ladder_set(&h->book, zq_side(e), e->price, (float)e->size);
        else if (a == ZQ_C) ladder_set(&h->book, zq_side(e), e->price, 0);
        else if (a == ZQ_T) add_dot(h, k, e);
    }
    raster(h, h->k);                           /* the newest one, so far */
}

void heat_rebuild(struct heat *h, const struct tape *t, size_t upto) {
    int64_t last = 0;
    for (size_t i = 0; i < upto; i++)
        if (t->ev[i].ts > last) last = t->ev[i].ts;
    ladder_clear(&h->book);
    blank(h);
    h->ndots = 0;
    h->cursor = 0;
    h->clock = 0;
    h->trade_avg = 0;
    h->k = upto ? t->ev[0].ts / h->dt : 0;
    apply(h, t, upto, last / h->dt - h->w + 1);
}

void heat_advance(struct heat *h, const struct tape *t, size_t upto) { apply(h, t, upto, INT64_MIN); }

int heat_tick(struct heat *h, int64_t ts) {
    if (ts > h->clock) h->clock = ts;
    int64_t k = h->clock / h->dt;
    if (k <= h->k) return 0;
    advance_to(h, k, INT64_MIN);
    raster(h, h->k);
    return 1;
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
    return 1;
}
