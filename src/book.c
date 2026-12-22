#include "book.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "zq.h"

static size_t slot_of(double price, size_t cap) {
    uint64_t k;
    memcpy(&k, &price, 8);
    return (size_t)((k * 0x9e3779b97f4a7c15ull) >> 32) & (cap - 1);
}

static struct level *probe(const struct side_map *m, double price) {
    for (size_t i = slot_of(price, m->cap);; i = (i + 1) & (m->cap - 1))
        if (!m->t[i].id || m->t[i].price == price) return &m->t[i];
}

/* Growing copies every level (~0.7 ms at 16k levels), so start big enough that BTC never has
 * to: it peaks around 15k levels a side, and this grows past 65k. 3 MB per side. Smaller is
 * slower (more levels share a run of slots), bigger too (more of it is out of the cache). */
#define START_SLOTS (1 << 17)

static int grow(struct side_map *m) {
    size_t cap = m->cap ? m->cap * 2 : START_SLOTS;
    struct side_map n = { calloc(cap, sizeof *n.t), cap, m->used };
    if (!n.t) return -1;
    for (size_t i = 0; i < m->cap; i++)
        if (m->t[i].id) *probe(&n, m->t[i].price) = m->t[i];
    free(m->t);
    *m = n;
    return 0;
}

void book_clear(struct book *b) {
    for (int s = 0; s < 2; s++) {
        if (b->side[s].t) memset(b->side[s].t, 0, b->side[s].cap * sizeof *b->side[s].t);
        b->side[s].used = 0;
    }
    b->next_id = 1;
}

void book_free(struct book *b) {
    for (int s = 0; s < 2; s++) free(b->side[s].t);
    memset(b, 0, sizeof *b);
}

/* Take a level out. Emptying its slot would cut short the search for any level past it that
 * landed further along, so those move back to where they'd be if it had never been there. */
static void erase(struct side_map *m, struct level *l) {
    size_t mask = m->cap - 1, i = (size_t)(l - m->t);
    for (size_t j = (i + 1) & mask; m->t[j].id; j = (j + 1) & mask) {
        size_t home = slot_of(m->t[j].price, m->cap);
        if (((j - home) & mask) >= ((j - i) & mask)) {         /* its home is at i or before */
            m->t[i] = m->t[j];
            i = j;
        }
    }
    m->t[i] = (struct level){ 0 };
    m->used--;
}

int book_set(struct book *b, int side, double price, double size, uint64_t *id) {
    struct side_map *m = &b->side[side];
    if (m->used * 2 >= m->cap && grow(m)) return -1;
    struct level *l = probe(m, price);
    if (!l->id) {
        if (size == 0) return -1;
        *l = (struct level){ price, size, b->next_id++ };
        m->used++;
        *id = l->id;
        return ZQ_A;
    }
    if (l->size == size) return -1;
    *id = l->id;
    if (size == 0) {
        erase(m, l);
        return ZQ_C;
    }
    l->size = size;
    return ZQ_M;
}

int book_put(struct book *b, int side, double price, double size, uint64_t id) {
    struct side_map *m = &b->side[side];
    if (m->used * 2 >= m->cap && grow(m)) return -1;
    struct level *l = probe(m, price);
    if (size == 0) {
        if (l->id) erase(m, l);
        return 0;
    }
    m->used += !l->id;
    *l = (struct level){ price, size, id };
    return 0;
}

size_t book_events(const struct book *b, int64_t ts, struct zq_event **buf, size_t *len, size_t *cap) {
    size_t need = *len + 1 + b->side[0].used + b->side[1].used;
    if (need > *cap) {
        struct zq_event *n = realloc(*buf, need * sizeof *n);
        if (!n) return 0;
        *buf = n;
        *cap = need;
    }
    size_t start = *len;
    struct zq_event *e = *buf;
    e[(*len)++] = zq_ev(ts, ZQ_R, ZQ_NONE, NAN, 0, 0, ZQ_SNAPSHOT | ZQ_MORE);
    for (int s = 0; s < 2; s++)
        for (size_t i = 0; i < b->side[s].cap; i++) {
            const struct level *l = &b->side[s].t[i];
            if (l->id) e[(*len)++] = zq_ev(ts, ZQ_A, s, l->price, l->size, l->id, ZQ_SNAPSHOT | ZQ_MORE);
        }
    e[*len - 1].bits &= ~ZQ_MORE;
    return *len - start;
}

const struct level *book_find(const struct book *b, int side, double price) {
    const struct side_map *m = &b->side[side];
    if (!m->cap) return NULL;
    const struct level *l = probe(m, price);
    return l->id ? l : NULL;
}
