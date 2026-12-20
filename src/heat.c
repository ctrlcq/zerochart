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

/* ---- the heatmap */

int heat_init(struct heat *h, double tick) {
    memset(h, 0, sizeof *h);
    h->book.tick = tick > 0 ? tick : 0.01;
    h->dt = 100000000;               /* 100 ms a column, Binance's pace */
    h->dp = h->book.tick;
    return 0;
}

void heat_free(struct heat *h) {
    free(h->cell);
    free(h->best_row[0]);
    free(h->best_row[1]);
    free(h->slot_k);
    free(h->dots);
    free(h->book.size[0]);
    free(h->book.size[1]);
}

int heat_resize(struct heat *h, int w, int h_) {
    free(h->cell);
    free(h->best_row[0]);
    free(h->best_row[1]);
    free(h->slot_k);
    h->w = w;
    h->h = h_;
    h->cell = calloc((size_t)w * h_, sizeof *h->cell);
    h->best_row[0] = malloc((size_t)w * sizeof(int16_t));
    h->best_row[1] = malloc((size_t)w * sizeof(int16_t));
    h->slot_k = malloc((size_t)w * sizeof(int64_t));
    if (!h->cell || !h->best_row[0] || !h->best_row[1] || !h->slot_k) return -1;
    for (int i = 0; i < w; i++) h->slot_k[i] = INT64_MIN;
    return 0;
}

static int row_of(const struct heat *h, double price) {
    double r = (h->top - price) / h->dp;
    return r >= 0 && r < h->h ? (int)r : -1;
}

/* Column k becomes the book as it is now: every row sums the levels in its price range. */
static void raster(struct heat *h, int64_t k) {
    int64_t slot = k % h->w;
    float *col = h->cell + slot * h->h;
    h->slot_k[slot] = k;
    const struct ladder *l = &h->book;
    if (!l->n) {
        memset(col, 0, (size_t)h->h * sizeof *col);
        h->best_row[0][slot] = h->best_row[1][slot] = -1;
        return;
    }
    for (int r = 0; r < h->h; r++) {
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
}

static void add_dot(struct heat *h, int64_t col, const struct zq_event *e) {
    struct dot *d = h->ndots ? &h->dots[h->ndots - 1] : NULL;
    int side = zq_side(e);
    h->trade_avg += (e->size - h->trade_avg) * 0.01;
    if (d && d->col == col && d->price == e->price && d->side == side) {
        d->size += (float)e->size;
        return;
    }
    if (h->ndots == h->dots_cap) {
        /* first drop what scrolled off */
        size_t keep = 0;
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
    h->dots[h->ndots++] = (struct dot){ col, e->price, (float)e->size, (uint8_t)side };
}

/* Columns before `from` would scroll off before anyone sees them, so they're skipped. */
static void apply(struct heat *h, const struct tape *t, size_t upto, int64_t from) {
    for (; h->cursor < upto; h->cursor++) {
        const struct zq_event *e = &t->ev[h->cursor];
        if (e->ts > h->clock) h->clock = e->ts;
        int64_t k = h->clock / h->dt;
        if (k > h->k) {
            if (k - h->k > h->w) h->k = k - h->w;
            for (; h->k < k; h->k++)          /* the columns in between are done */
                if (h->k >= from) raster(h, h->k);
        }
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
    for (int i = 0; i < h->w; i++) h->slot_k[i] = INT64_MIN;
    h->ndots = 0;
    h->cursor = 0;
    h->clock = 0;
    h->k = upto ? t->ev[0].ts / h->dt : 0;
    apply(h, t, upto, last / h->dt - h->w + 1);
}

void heat_advance(struct heat *h, const struct tape *t, size_t upto) { apply(h, t, upto, INT64_MIN); }

void heat_center(struct heat *h, double price) { h->top = price + 0.5 * h->h * h->dp; }

double heat_mid(const struct heat *h) {
    const struct ladder *l = &h->book;
    if (!l->n || l->best[0] < 0 || l->best[1] >= l->n) return NAN;
    return (l->best[0] + l->best[1] + 2 * l->base) * l->tick / 2;
}
