#include "book.h"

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

/* Growing copies every level (~0.7 ms at 16k levels), so start big enough that a day of
 * BTC never has to. 6 MB per side, and the OS only hands over the pages that get used. */
#define START_SLOTS (1 << 18)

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
    double was = l->size;
    if (was == size) return -1;
    l->size = size;
    *id = l->id;
    return size == 0 ? ZQ_C : was == 0 ? ZQ_A : ZQ_M;
}

const struct level *book_find(const struct book *b, int side, double price) {
    const struct side_map *m = &b->side[side];
    if (!m->cap) return NULL;
    const struct level *l = probe(m, price);
    return l->id ? l : NULL;
}
