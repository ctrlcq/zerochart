#define _GNU_SOURCE
#include "past.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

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

struct seg *past_from(const struct past *p, int64_t ts) {
    struct seg *g = p->oldest;
    while (g && g->next && g->next->ev[0].ts <= ts) g = g->next;
    return g;
}

void past_free(struct past *p) {
    while (p->oldest) drop_oldest(p);
}
