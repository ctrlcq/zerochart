#pragma once
#include <stddef.h>
#include <stdint.h>

#include "zq.h"

/* The last hour or so, in memory, for clients that ask for history. It's cut into pieces that
 * each start with the full book, so reading can start at any of them and old ones just drop
 * off the end. */
struct seg {
    struct seg *next;
    struct zq_event *ev;
    size_t n, cap;
    size_t skip;        /* the book we put at its start. Coming from the piece before, skip it */
    int readers;        /* clients in the middle of it: don't free it */
};

struct past {
    struct seg *oldest, *newest;
    int64_t keep;       /* ns. 0: off */
};

/* What one exchange message made. -1: out of memory. */
int past_add(struct past *p, const struct zq_event *ev, size_t n);
/* Time for the next piece: give past_cut the full book as events. */
int past_due(const struct past *p, int64_t ts);
int past_cut(struct past *p, const struct zq_event *book, size_t n);
/* A recording's events from `from` up to `until`, as if they'd just come in. It has to start with
 * a full book, like every .zq does. */
int past_load(struct past *p, const struct zq_event *ev, size_t n, int64_t from, int64_t until);
/* The newest piece that starts at or before ts, else the oldest. NULL when there's nothing. */
struct seg *past_from(const struct past *p, int64_t ts);
void past_free(struct past *p);
