/* Jump back and forth through a .zq and check every frame against one drawn from scratch.
 * Going back starts from a checkpoint and keeps the columns still on screen, so this is
 * where it'd go subtly wrong.
 *
 * usage: tests/heatcheck file.zq [jumps] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/heat.h"

static int setup(struct heat *h, const struct zq_data *d, int64_t dt, double dp) {
    heat_init(h, 0.01);
    h->dt = dt;
    if (heat_resize(h, 700, 300)) return -1;
    h->dot = 4;
    h->dp = dp;
    struct tape t = { .ev = d->events, .n = d->count };
    int64_t k = (d->events[d->count / 2].ts) / dt;
    heat_goto(h, &t, t.n, k);
    heat_center(h, heat_mid(h));
    return 0;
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
    /* time per column and price per row: 4 ticks a row, 13 (columns made from the one before
     * matter most there), and a fifth of a tick (they can't be) */
    const struct { int64_t dt; double dp; } cases[] = {
        { 25000000, 0.04 }, { 100000000, 0.04 }, { 1000000000, 0.04 }, { 100000000, 0.13 }, { 100000000, 0.002 },
    };
    struct tape t = { .ev = d.events, .n = d.count };
    srand(1);
    for (size_t z = 0; z < sizeof cases / sizeof *cases; z++) {
        int64_t dt = cases[z].dt;
        struct heat a, b;                      /* a jumps around, b is drawn from scratch */
        setup(&a, &d, cases[z].dt, cases[z].dp);
        setup(&b, &d, cases[z].dt, cases[z].dp);
        b.top = a.top;
        b.view = a.view;
        int64_t lo = d.events[0].ts / dt + 10, hi = d.events[d.count - 1].ts / dt;
        int64_t prev = (lo + hi) / 2, x0, y0;
        heat_rebuild(&a, &t, t.n, prev);
        heat_compose(&a, &x0, &y0);
        b.ref = a.ref;
        b.ref_dp = a.ref_dp;
        uint8_t *m = malloc((size_t)a.w * a.hb * 3);
        memcpy(m, a.comp, (size_t)a.w * a.hb * 3);
        for (int i = 0; i < jumps; i++) {
            int64_t end;
            switch (rand() % 3) {                 /* small steps both ways, and big jumps */
            case 0: end = a.k - 1 - rand() % 40; break;
            case 1: end = a.k + 1 + rand() % 40; break;
            default: end = lo + rand() % (hi - lo + 1); break;
            }
            if (end < lo) end = lo;
            if (end > hi) end = hi;
            int64_t x, y;
            if (rand() % 2) heat_goto(&a, &t, t.n, end + (rand() % 2 ? 1 : -1) * (1 + rand() % 30));
            heat_goto(&a, &t, t.n, end);        /* sometimes twice before a frame, like zc gliding */
            int what = heat_compose(&a, &x, &y);
            size_t n = (size_t)a.w * a.hb * 3, diff = 0, stride = (size_t)a.w * 3;
            if (what == 2) memcpy(m, a.comp, n);  /* the terminal's copy: only what zc would send */
            else if (what == 1)
                for (int64_t k = x > y - a.w + 1 ? x : y - a.w + 1; k <= y; k++)
                    for (int r = 0; r < a.hb; r++) memcpy(m + r * stride + k % a.w * 3, a.comp + r * stride + k % a.w * 3, 3);
            heat_rebuild(&b, &t, t.n, end);
            heat_compose(&b, &x, &y);
            if (heat_set_ref(&a, b.ref)) {      /* a rebuild picks its colour scale: zc does that each second */
                heat_compose(&a, &x, &y);
                memcpy(m, a.comp, n);
            }
            for (size_t j = 0; j < n; j++) diff += m[j] != b.comp[j];
            if (diff || a.k != b.k || heat_mid(&a) != heat_mid(&b)) {
                if (bad < 5) {
                    int64_t c0 = INT64_MAX, c1 = INT64_MIN;     /* which columns, from the right edge */
                    for (size_t j = 0; j < n; j++)
                        if (m[j] != b.comp[j]) {
                            int64_t s = (int64_t)(j / 3 % a.w), k = a.k - ((a.k - s) % a.w + a.w) % a.w;
                            if (a.k - k < c0) c0 = a.k - k;
                            if (a.k - k > c1) c1 = a.k - k;
                        }
                    printf("dt %lld ms, jump %d (by %lld): %zu bytes differ, %lld..%lld columns from the right, "
                           "%zu vs %zu dots\n",
                           (long long)(dt / 1000000), i, (long long)(end - prev), diff, (long long)c0,
                           (long long)c1, a.ndots, b.ndots);
                }
                bad++;
            }
            prev = end;
        }
        printf("dt %4lld ms, %5.3f a row: %d jumps, %zu checkpoints, %d wrong so far\n", (long long)(dt / 1000000),
               cases[z].dp, jumps, a.ncp, bad);
        heat_free(&a);
        heat_free(&b);
        free(m);
    }
    puts(bad ? "heatcheck: FAILED" : "heatcheck: ok");
    return bad != 0;
}
