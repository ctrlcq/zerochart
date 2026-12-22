#pragma once
#include <stddef.h>
#include <stdint.h>

struct level {
    double price, size;     /* never 0: a level that goes is taken out, and comes back with a new id */
    uint64_t id;            /* 0: empty slot */
};

struct side_map {
    struct level *t;
    size_t cap, used;
};

struct book {
    struct side_map side[2];
    uint64_t next_id;
};

void book_clear(struct book *b);
void book_free(struct book *b);
/* The event this change is (ZQ_A, ZQ_M, ZQ_C), or -1 when nothing changed. */
int book_set(struct book *b, int side, double price, double size, uint64_t *id);
/* The other way around: what an event (A, M or C with size 0) says about a level, its id included. */
int book_put(struct book *b, int side, double price, double size, uint64_t id);
const struct level *book_find(const struct book *b, int side, double price);
/* Appends the book as events to buf[*len..]: an R, then every level, all SNAPSHOT, and MORE
 * on all but the last. Returns how many, 0 if out of memory. */
struct zq_event;
size_t book_events(const struct book *b, int64_t ts, struct zq_event **buf, size_t *len, size_t *cap);
