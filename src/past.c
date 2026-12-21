#define _GNU_SOURCE
#include "past.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "book.h"

#define START ((size_t)1 << 20)         /* bytes */

/* mremap moves the pages, not the bytes, so growing never copies. */
static int append(struct seg *g, const struct zq_event *ev, size_t n) {
    if (g->n + n > g->cap) {
        size_t was = g->cap * sizeof *ev, len = was ? was : START;
        while (len < (g->n + n) * sizeof *ev) len *= 2;
        void *m = was ? mremap(g->ev, was, len, MREMAP_MAYMOVE)
                      : mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) return -1;
        g->ev = m;
        g->cap = len / sizeof *ev;
    }
    memcpy(g->ev + g->n, ev, n * sizeof *ev);
    g->n += n;
    return 0;
}

static void drop_oldest(struct past *p) {
    struct seg *g = p->oldest;
    p->oldest = g->next;
    if (!p->oldest) p->newest = NULL;
    munmap(g->ev, g->cap * sizeof *g->ev);
    free(g);
}

static int start(struct past *p, const struct zq_event *ev, size_t n, size_t skip) {
    struct seg *g = calloc(1, sizeof *g);
    if (!g || append(g, ev, n)) { free(g); return -1; }
    g->skip = skip;
    if (p->newest) p->newest->next = g;
    else p->oldest = g;
    p->newest = g;
    while (p->oldest->next && p->oldest->next->ev[0].ts <= ev[0].ts - p->keep && !p->oldest->readers) drop_oldest(p);
    return 0;
}

int past_add(struct past *p, const struct zq_event *ev, size_t n) {
    if (p->keep <= 0 || !n) return 0;
    if (zq_action(ev) == ZQ_R) return start(p, ev, n, 0);       /* a resync brings its own book */
    return p->newest ? append(p->newest, ev, n) : 0;
}

int past_due(const struct past *p, int64_t ts) {
    int64_t every = p->keep / 12, min = 5000000000, max = 300000000000;
    every = every < min ? min : every > max ? max : every;
    return p->newest && ts - p->newest->ev[0].ts >= every;
}

int past_cut(struct past *p, const struct zq_event *book, size_t n) { return n ? start(p, book, n, n) : 0; }

int past_load(struct past *p, const struct zq_event *ev, size_t n, int64_t from, int64_t until) {
    if (p->keep <= 0) return 0;
    struct book b = { 0 };
    struct zq_event *snap = NULL;
    size_t len, cap = 0, done = 0, i = 0;       /* everything before `done` is in */
    int on = 0, bad = 0;                        /* on: it's got to `from` */
    while (i < n && !bad) {
        size_t start = i;                       /* one message at a time: its flags say where it ends */
        int64_t ts = ev[i].ts;
        if (ts >= until) break;
        int reset = zq_action(&ev[i]) == ZQ_R;
        if (reset) book_clear(&b);
        do {
            const struct zq_event *e = &ev[i];
            if (zq_action(e) <= ZQ_M && zq_side(e) <= ZQ_ASK)
                bad |= book_put(&b, zq_side(e), e->price, zq_action(e) == ZQ_C ? 0 : e->size, zq_id(e));
        } while (zq_flags(&ev[i++]) & ZQ_MORE && i < n);

        if (!on && ts < from) continue;
        if (reset) {                            /* has its own book */
            if (on) bad |= past_add(p, ev + done, start - done);
            bad |= past_add(p, ev + start, i - start);
        } else if (!on || past_due(p, ts)) {
            if (on) bad |= past_add(p, ev + done, i - done);
            len = 0;
            size_t k = book_events(&b, ts, &snap, &len, &cap);
            bad |= !k || past_cut(p, snap, k);
        } else {
            continue;
        }
        on = 1;
        done = i;
    }
    if (on) bad |= past_add(p, ev + done, i - done);
    book_free(&b);
    free(snap);
    return bad ? -1 : 0;
}

struct seg *past_from(const struct past *p, int64_t ts) {
    struct seg *g = p->oldest;
    while (g && g->next && g->next->ev[0].ts <= ts) g = g->next;
    return g;
}

void past_free(struct past *p) {
    while (p->oldest) drop_oldest(p);
}
