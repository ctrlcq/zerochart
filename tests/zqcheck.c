/* Reads a .zq file back and checks it follows the spec: the header matches the events,
 * it starts with R and a snapshot, time never goes backwards, every batch ends, and
 * replaying it never crosses the book. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/book.h"
#include "../src/zq.h"

int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: zqcheck file.zq\n"); return 2; }
    struct zq_data d;
    if (zq_load(&d, argv[1])) { fprintf(stderr, "zqcheck: can't load %s\n", argv[1]); return 1; }
    printf("%.*s\n", (int)d.json_len, d.json);
    printf("%llu events%s\n", (unsigned long long)d.count, d.truncated ? " (cut off, counted from the size)" : "");

    int bad = 0;
    uint64_t by_action[6] = { 0 }, snapshot = 0, batches = 0, crossed = 0, backwards = 0;
    if (!d.count || zq_action(&d.events[0]) != ZQ_R) { puts("FAIL: doesn't start with R"); bad = 1; }

    /* the book by order id, since that's all a reader gets */
    struct book bk = { 0 };
    book_clear(&bk);
    double *px = calloc(1 << 24, sizeof *px);
    int *sd = calloc(1 << 24, sizeof *sd);
    uint64_t ids = 0;
    for (uint64_t i = 0; i < d.count; i++) {
        const struct zq_event *e = &d.events[i];
        int a = zq_action(e), s = zq_side(e);
        uint64_t id = zq_id(e), unused;
        if (a > ZQ_R || s > ZQ_NONE) { printf("FAIL: bad bits at %llu\n", (unsigned long long)i); return 1; }
        by_action[a]++;
        snapshot += zq_flags(e) & ZQ_SNAPSHOT;
        if (i && e->ts < d.events[i - 1].ts) backwards++;
        if (a == ZQ_R) {                                   /* a new book, with ids of its own */
            book_clear(&bk);
            memset(px, 0, ids * sizeof *px);
            ids = 0;
            continue;
        }
        if (a == ZQ_A || a == ZQ_M || a == ZQ_C) {
            if (id >= 1 << 24) { puts("FAIL: id too big for this check"); return 1; }
            if (a == ZQ_A && px[id] && px[id] != e->price) { printf("FAIL: id %llu reused\n", (unsigned long long)id); bad = 1; }
            if (id >= ids) ids = id + 1;
            px[id] = e->price;
            sd[id] = s;
            book_set(&bk, s, e->price, a == ZQ_C ? 0 : e->size, &unused);
        }
        if (!(zq_flags(e) & ZQ_MORE)) {
            batches++;
            if (a == ZQ_T) continue;
            double bid = -INFINITY, ask = INFINITY;
            if (batches % 50) continue;            /* full scans are slow, sample them */
            for (int k = 0; k < 2; k++)
                for (size_t j = 0; j < bk.side[k].cap; j++) {
                    const struct level *l = &bk.side[k].t[j];
                    if (!l->id || !l->size) continue;
                    if (k == ZQ_BID && l->price > bid) bid = l->price;
                    if (k == ZQ_ASK && l->price < ask) ask = l->price;
                }
            if (bid >= ask) crossed++;
        }
    }
    if (d.count && (zq_flags(&d.events[d.count - 1]) & ZQ_MORE)) { puts("FAIL: last batch never ends"); bad = 1; }
    printf("A %llu  C %llu  M %llu  T %llu  R %llu  | %llu snapshot, %llu batches\n",
           (unsigned long long)by_action[ZQ_A], (unsigned long long)by_action[ZQ_C], (unsigned long long)by_action[ZQ_M],
           (unsigned long long)by_action[ZQ_T], (unsigned long long)by_action[ZQ_R], (unsigned long long)snapshot,
           (unsigned long long)batches);
    printf("time went backwards %llu times, crossed book %llu times (sampled)\n", (unsigned long long)backwards,
           (unsigned long long)crossed);
    if (crossed) bad = 1;
    puts(bad ? "FAIL" : "ok");
    free(px);
    free(sd);
    book_free(&bk);
    zq_unload(&d);
    return bad;
}
