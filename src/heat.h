#pragma once
#include <stddef.h>
#include <stdint.h>

#include "zq.h"

/* Every event zc has, in the order it got them. A file's events are used in place. */
struct tape {
    const struct zq_event *ev;
    struct zq_event *own;       /* live: grows */
    size_t n, cap;
};
int tape_add(struct tape *t, const struct zq_event *ev, size_t n);

/* The book by tick number: a price range is a slice of memory, which is what drawing wants. */
struct ladder {
    double tick;
    int64_t base;               /* tick number of slot 0 */
    int64_t n;
    float *size[2];             /* by side */
    int64_t best[2];            /* slot of the best bid (-1: none) and best ask (n: none) */
};

struct dot { int64_t col; double price; float size; uint8_t side; };

/* A heatmap: one pixel column per dt of time, one row per dp of price. Columns are a ring,
 * absolute column k lives in slot k % w, so time moving on never copies anything. */
struct heat {
    int w, h;
    int64_t dt;                 /* ns per column */
    double top, dp;             /* price at the top edge, price per row */
    float *cell;                /* w * h, one column after another */
    int16_t *best_row[2];       /* best bid / ask per column, -1 when off screen */
    int64_t *slot_k;            /* which column each slot holds right now */
    int64_t k;                  /* the newest column */
    struct dot *dots;           /* trades, merged per column and price */
    size_t ndots, dots_cap;
    struct ladder book;         /* the book at `clock` */
    size_t cursor;              /* next tape event */
    int64_t clock;              /* newest ts applied, so "mostly ascending" never goes back */
    double trade_avg;           /* for sizing dots */
};

int heat_init(struct heat *h, double tick);
void heat_free(struct heat *h);
int heat_resize(struct heat *h, int w, int h_);
/* From scratch: replays tape[0..upto). Needed after zooming or panning. */
void heat_rebuild(struct heat *h, const struct tape *t, size_t upto);
/* Apply tape[cursor..upto) and draw the columns that changed. */
void heat_advance(struct heat *h, const struct tape *t, size_t upto);
/* Puts `price` in the middle. */
void heat_center(struct heat *h, double price);
double heat_mid(const struct heat *h);
