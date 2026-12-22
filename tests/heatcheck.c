/* Jump back and forth through a .zq and check every frame against one drawn from scratch.
 * Going back starts from a checkpoint and keeps the columns still on screen, so this is
 * where it'd go subtly wrong. Halfway it also loses the start of its tape, and later the end,
 * which it gets back: what zc does when it's been open for hours, and when it reconnects.
 *
 * usage: tests/heatcheck file.zq [jumps] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <math.h>

#include "../src/book.h"
#include "../src/heat.h"

static int setup(struct heat *h, const struct zq_data *d, int64_t dt, double dp) {
    heat_init(h, 0.01);
    h->dt = dt;
    if (heat_resize(h, 700, 300)) return -1;
    h->dot = 4;
    heat_zoom(h, dp);
    struct tape t = { .ev = d->events, .n = d->count };
    int64_t k = (d->events[d->count / 2].ts) / dt;
    heat_goto(h, &t, t.n, k);
    heat_center(h, heat_mid(h));
    return 0;
}

/* Coins that cost 40 ticks or 800 million, with the first level of the book miles from the price and
 * a trade before there's anything to draw. Then the best ones go, and the next is far away. */
static int odd_books(void) {
    static const struct { double tick, bid, ask, far, next; } c[] = {
        { 1e-8, 39e-8, 40e-8, 400e-8, 20e-8 },      { 0.01, 0.27, 0.28, 3, 0.01 },
        { 0.0001, 0.6711, 0.6714, 2.4, 0.2 },       { 0.01, 45000.01, 45000.02, 150000, 0.01 },
        { 1, 831221973, 831457217, 900000000, 790000000 },
    };
    int bad = 0;
    for (size_t i = 0; i < sizeof c / sizeof *c; i++) {
        int64_t s = 1000000000, at = 1000 * s;
        const struct zq_event ev[] = {
            zq_ev(at, ZQ_R, ZQ_NONE, NAN, 0, 0, ZQ_SNAPSHOT | ZQ_MORE),
            zq_ev(at, ZQ_A, ZQ_ASK, c[i].far, 1, 1, ZQ_SNAPSHOT | ZQ_MORE),
            zq_ev(at, ZQ_A, ZQ_BID, c[i].next, 2, 2, ZQ_SNAPSHOT | ZQ_MORE),
            zq_ev(at, ZQ_A, ZQ_ASK, c[i].ask, 3, 3, ZQ_SNAPSHOT | ZQ_MORE),
            zq_ev(at, ZQ_A, ZQ_BID, c[i].bid, 4, 4, ZQ_SNAPSHOT),
            zq_ev(at + s, ZQ_T, ZQ_BID, c[i].ask, 1, 0, 0),
            zq_ev(at + 2 * s, ZQ_C, ZQ_BID, c[i].bid, 0, 4, ZQ_MORE),
            zq_ev(at + 2 * s, ZQ_C, ZQ_ASK, c[i].ask, 0, 3, 0),
        };
        struct tape t = { .ev = ev, .n = sizeof ev / sizeof *ev };
        struct heat h;
        struct span what[2];
        heat_init(&h, c[i].tick);
        if (heat_resize(&h, 300, 200)) return 1;
        heat_goto(&h, &t, 6, (at + s) / h.dt);
        heat_compose(&h, what);                 /* no price range yet, like zc's first frame */
        double mid = heat_mid(&h), want = (c[i].bid + c[i].ask) / 2;
        heat_zoom(&h, c[i].far / h.h);          /* all of it: 3 screens are kept */
        heat_center(&h, mid);
        heat_rebuild(&h, &t, t.n, (at + 2 * s) / h.dt);
        double after = heat_mid(&h), then = (c[i].next + c[i].far) / 2, sum = 0;
        for (int b = 0; b < h.nb; b++) sum += h.cell[h.k % h.w * h.hb + b];
        if (fabs(mid - want) > c[i].tick / 4 || fabs(after - then) > c[i].tick / 4 || fabs(sum - 3) > 1e-6)
            printf("odd book %zu: middle %g, not %g, then %g, not %g, %g in it, not 3\n", i, mid, want, after, then, sum), bad++;
        heat_free(&h);
    }
    printf("odd books: %d wrong\n", bad);
    return bad;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: heatcheck file.zq [jumps]\n");
        return 2;
    }
    struct zq_data d;
    if (zq_load(&d, argv[1])) {
        fprintf(stderr, "heatcheck: can't read %s\n", argv[1]);
        return 1;
    }
    int jumps = argc > 2 ? atoi(argv[2]) : 200, bad = 0;
    /* a hole in the middle: 20 seconds of nobody recording, then the whole book again */
    size_t cut = d.count / 2, len = 0, cap = 0;
    int64_t hole = 0, back;
    struct zq_event *snap = NULL;
    struct book bk = { 0 };
    for (size_t i = 0; i < cut; i++) {
        const struct zq_event *e = &d.events[i];
        if (e->ts > hole) hole = e->ts;
        if (zq_action(e) == ZQ_R) book_clear(&bk);
        if (zq_action(e) <= ZQ_M) book_put(&bk, zq_side(e), e->price, zq_action(e) == ZQ_C ? 0 : e->size, zq_id(e));
    }
    back = hole + 20000000000;
    if (!book_events(&bk, back, &snap, &len, &cap)) return 1;
    struct zq_event *ev = malloc((d.count + len) * sizeof *ev);
    if (!ev) return 1;
    memcpy(ev, d.events, cut * sizeof *ev);
    memcpy(ev + cut, snap, len * sizeof *ev);
    memcpy(ev + cut + len, d.events + cut, (d.count - cut) * sizeof *ev);
    d.count += len;
    for (size_t i = cut + len; i < d.count; i++) ev[i].ts += back - hole;
    d.events = ev;
    book_free(&bk);
    free(snap);
    /* time per column and price per row: bands of 20 ticks, 1000 (many levels in each), and one */
    const struct { int64_t dt; double dp; } cases[] = {
        { 25000000, 0.04 }, { 100000000, 0.04 }, { 1000000000, 0.04 }, { 100000000, 2 }, { 100000000, 0.002 },
    };
    struct tape t = { .ev = d.events, .n = d.count };
    srand(1);
    pid_t pid[sizeof cases / sizeof *cases];
    for (size_t z = 0; z < sizeof cases / sizeof *cases; z++) {
        if ((pid[z] = fork())) continue;        /* all of them at once */
        struct tape own = { 0 };                /* a's copy, which loses and regains parts */
        size_t lost = 0;
        if (tape_add(&own, d.events, d.count)) return 1;
        int64_t dt = cases[z].dt;
        struct heat a, b;                      /* a jumps around, b is drawn from scratch */
        setup(&a, &d, cases[z].dt, cases[z].dp);
        setup(&b, &d, cases[z].dt, cases[z].dp);
        b.top = a.top;
        b.view = a.view;
        int64_t lo = d.events[0].ts / dt + 10, hi = d.events[d.count - 1].ts / dt;
        int64_t prev = (lo + hi) / 2, sent = 0, seen = 0;
        struct span what[2];
        struct marks mk = { 0 };
        uint8_t *tile = calloc((size_t)128 * a.h, 4);
        size_t off = 0, sums = 0, lates = 0, ghosts = 0;
        heat_rebuild(&a, &own, own.n, prev);
        heat_compose(&a, what);
        b.ref = a.ref;
        b.ref_band = a.ref_band;
        uint8_t *m = malloc((size_t)a.w * a.hb * 3);
        memcpy(m, a.comp, (size_t)a.w * a.hb * 3);
        for (int i = 0; i < jumps; i++) {
            if (i == jumps / 2 && (lost = heat_trim(&a, own.n / 2))) {
                tape_trim(&own, lost);
                int64_t first = a.cp[0].clock / dt + a.w + 20;      /* from here on nothing on screen is lost */
                if (first < hi) lo = first;
                if (prev < lo) prev = lo;
                heat_rebuild(&a, &own, own.n, prev);
                /* Panned left past where the tape starts now, a step at a time, and back: nothing
                 * is known there, so it stays empty. */
                int64_t start = a.cp[0].clock / dt, e = prev;
                for (int dir = -1; dir <= 1; dir += 2)
                    while (dir < 0 ? e > start - a.w / 2 : e < prev) {
                        e += dir * (1 + rand() % 40);
                        if (dir > 0 && e > prev) e = prev;
                        heat_goto(&a, &own, own.n, e);
                        for (int64_t k = a.k - a.w + 1; k < start && k <= a.k; k++) {
                            int64_t s = k % a.w;
                            for (int q = 0; q < a.nb; q++) ghosts += a.cell[s * a.hb + q] != 0;
                            ghosts += !isnan(a.best_px[0][s]) || !isnan(a.best_px[1][s]);
                        }
                    }
            }
            if (i == jumps * 3 / 4) {
                size_t n = own.n - own.n / 3;
                own.n = n;
                heat_cut(&a, n);
                tape_add(&own, d.events + lost + n, d.count - lost - n);
                heat_rebuild(&a, &own, own.n, prev);
            }
            int64_t end;
            switch (rand() % 3) {                 /* small steps both ways, and big jumps */
            case 0: end = a.k - 1 - rand() % 40; break;
            case 1: end = a.k + 1 + rand() % 40; break;
            default: end = lo + rand() % (hi - lo + 1); break;
            }
            if (end < lo) end = lo;
            if (end > hi) end = hi;
            int small = llabs(end - a.k) <= 40 && a.slot_k[a.k % a.w] == a.k;
            if (rand() % 2) heat_goto(&a, &own, own.n, end + (rand() % 2 ? 1 : -1) * (1 + rand() % 30));
            if (end > a.k && rand() % 2) {         /* or the last bit of it comes in late, a message at a time */
                int64_t late = end - rand() % 60;
                size_t c = 0, e;
                while (c < own.n && own.ev[c].ts / dt < late) c++;
                int reset = 0;                  /* zc draws it all again after one of those */
                for (e = c; e < own.n && own.ev[e].ts / dt <= end; e++) reset |= zq_action(&own.ev[e]) == ZQ_R;
                if (!reset && c && c < e) {
                    heat_cut(&a, c);            /* it hasn't seen any of it yet */
                    heat_rebuild(&a, &own, c, end);
                    small = 0;
                    for (; c < e; c += 1 + (size_t)(rand() % 2000)) heat_goto(&a, &own, c, end), lates++;
                }
            }
            heat_goto(&a, &own, own.n, end);       /* sometimes twice before a frame, like zc gliding */
            int all = heat_compose(&a, what) == 2;
            size_t n = (size_t)a.w * a.hb * 3, diff = 0, stride = (size_t)a.w * 3;
            if (all) memcpy(m, a.comp, n);        /* the terminal's copy: only what zc would send */
            for (int s = 0; !all && s < 2; s++)
                for (int64_t k = what[s].lo; k <= what[s].hi; k++, sent += small)
                    for (int r = 0; r < a.hb; r++) memcpy(m + r * stride + k % a.w * 3, a.comp + r * stride + k % a.w * 3, 3);
            seen += small && !all;
            /* the newest column against the book: a band has everything from its price up to the next */
            double full = 0, bids = 0, top = a.top / 0.01;
            for (int q = 0; q < a.nb && !a.stale; q++) {        /* just went back: it's not that column's book */
                int64_t from = llround(top) - (q + 1) * a.band - a.book.base;
                for (int64_t l = from < 0 ? 0 : from; l < from + a.band && l < a.book.n; l++)
                    full += a.book.size[0][l] + a.book.size[1][l], bids += a.book.size[0][l];
                float side[2];
                heat_sizes(&a, q, 1, side);         /* the ladder: which of it is bids */
                sums += a.slot_k[a.k % a.w] == a.k && fabs(bids - side[0]) + fabs(full - bids - side[1]) > 2e-3 + full * 2e-5;
                bids = 0;
                float cell = a.cell[a.k % a.w * a.hb + q];
                sums += fabs(full - cell) > 1e-3 + full * 1e-5;
                full = 0;
            }
            heat_rebuild(&b, &t, t.n, end);
            heat_compose(&b, what);
            if (a.ref != b.ref) {               /* a rebuild picks its colour scale, unless it's nearly the same */
                a.ref = b.ref * 2;
                heat_set_ref(&a, b.ref);
                heat_compose(&a, what);
                memcpy(m, a.comp, n);
            }
            /* Not the leftmost column: its best bid/ask line joins the column before, and from
             * scratch there isn't one. */
            size_t left = (size_t)((a.k + 1) % a.w);
            for (int r = 0; r < a.hb; r++) memcpy(m + r * stride + left * 3, b.comp + r * stride + left * 3, 3);
            for (size_t j = 0; j < n; j++) diff += m[j] != b.comp[j];
            /* Zooming draws the best bid/ask and the trades on their own, at any zoom. At this one, over
             * the plain heatmap, that has to give the same picture. Where bubbles overlap, blending them
             * into each other first rounds differently: up to 12 of 255 off where there are many. */
            for (int64_t k = b.k - b.w + 1; k <= b.k; k++)      /* in the hole there's nothing at all */
                for (int q = 0; k > hole / dt && k < back / dt && q < b.nb; q++) sums += b.cell[k % b.w * b.hb + q] != 0;
            marks_take(&mk, &b);
            struct cam c = { b.top - b.view * b.dp, b.dp, (double)(b.k + 1) * (double)dt, (double)dt };
            for (int x0 = 0; x0 < b.w; x0 += 128) {
                int tw = b.w - x0 < 128 ? b.w - x0 : 128, r0 = b.h, r1 = -1;
                marks_draw(&mk, NULL, &c, b.w, b.h, x0, tw, tile, &r0, &r1);
                for (int r = 0; r < b.h; r++)
                    for (int x = x0 ? 0 : 1; x < tw; x++) {     /* the leftmost again */
                        const uint8_t *p = tile + ((size_t)r * tw + x) * 4;
                        size_t at = (size_t)(b.view + r) * stride + (size_t)((b.k - b.w + 1 + x0 + x) % b.w) * 3;
                        for (int c3 = 0; c3 < 3; c3++)
                            off += abs(b.pix[at + c3] + (p[c3] - b.pix[at + c3]) * p[3] / 255 - b.comp[at + c3]) > 12;
                        off += p[3] && (r < r0 || r > r1);
                    }
                memset(tile, 0, (size_t)tw * b.h * 4);
            }
            double mid = heat_mid(&a), mid_b = heat_mid(&b);        /* none in the hole */
            if (diff || a.k != b.k || (mid != mid_b && !(isnan(mid) && isnan(mid_b)))) {
                if (bad < 5) {
                    int64_t c0 = INT64_MAX, c1 = INT64_MIN;     /* which columns, from the right edge */
                    for (size_t j = 0; j < n; j++)
                        if (m[j] != b.comp[j]) {
                            int64_t s = (int64_t)(j / 3 % a.w), k = a.k - ((a.k - s) % a.w + a.w) % a.w;
                            if (a.k - k < c0) c0 = a.k - k;
                            if (a.k - k > c1) c1 = a.k - k;
                        }
                    printf("dt %lld ms, jump %d (by %lld): %zu bytes differ, %lld..%lld columns from the right, "
                           "%zu vs %zu dots, full colour at %g vs %g\n",
                           (long long)(dt / 1000000), i, (long long)(end - prev), diff, (long long)c0,
                           (long long)c1, a.ndots, b.ndots, a.ref, b.ref);
                }
                bad++;
            }
            prev = end;
        }
        long each = seen ? (long)(sent / seen) : 0;     /* a step of up to 40 columns has to stay cheap */
        if (each > 150 || off || sums || ghosts) bad++;
        printf("dt %4lld ms, bands of %4lld ticks, %d px: %d jumps, %zu late, %zu checkpoints, %zu events trimmed, "
               "%ld of %d columns sent a step, %zu sums off, %zu marks off, %zu before the start, %d wrong\n",
               (long long)(dt / 1000000), (long long)a.band, a.px, jumps, lates, a.ncp, lost, each, a.w, sums, off,
               ghosts, bad);
        marks_free(&mk);
        free(tile);
        heat_free(&a);
        heat_free(&b);
        free(m);
        free(ev);
        return bad != 0;
    }
    for (size_t z = 0; z < sizeof cases / sizeof *cases; z++) {
        int st;
        bad += waitpid(pid[z], &st, 0) < 0 || st;
    }
    free(ev);
    bad += odd_books();
    puts(bad ? "heatcheck: FAILED" : "heatcheck: ok");
    return bad != 0;
}
