#pragma once
#include <stddef.h>
#include <stdint.h>

struct level {
    double price, size;     /* size 0: not in the book now, but the id is kept */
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
const struct level *book_find(const struct book *b, int side, double price);
