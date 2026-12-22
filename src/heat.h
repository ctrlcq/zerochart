#pragma once
#include <stddef.h>
#include <stdint.h>

#include "zq.h"

/* Every event zc has, in the order it got them. A file's events are used in place. */
struct tape {
    const struct zq_event *ev;
    struct zq_event *own;       /* live: grows at the end, drops off the start */
    size_t n, cap;
};
int tape_add(struct tape *t, const struct zq_event *ev, size_t n);
/* Forget the first n. n has to be whole checkpoints, see heat_trim. */
void tape_trim(struct tape *t, size_t n);

/* The book by tick number: a price range is a slice of memory, which is what drawing wants. */
struct ladder {
    double tick;
    int64_t base;               /* tick number of slot 0 */
    int64_t n;
    float *size[2];             /* by side */
    uint64_t *has[2];           /* a bit per slot that isn't 0: there are millions, mostly empty */
    uint64_t *some;             /* a bit per word of `has` that ever had one, either side */
    int64_t best[2];           /* slot of the best bid (-1: none) and best ask (n: none) */
    int64_t lo, hi;             /* every level ever set is in here */
};

/* A trade off the tape, and how much was trading around then. */
struct trade {
    int64_t ts;
    int32_t tick;
    uint32_t at;                /* which event it was, counted from the first one ever */
    float size;                 /* below 0: sold */
    float avg, vol, secs;       /* the average trade, and volume over time: mostly the last 10 minutes */
};

/* Trades that would cover each other, as one bubble in the middle of them. The grid that decides
 * is about as fine as a bubble is big, so there are never many more than you can see. The scale
 * is what was normal when it started: a finished one never changes size. */
struct dot {
    int64_t col, cell, level;   /* where it's drawn, and its place in the grid: time, price */
    double price, off;          /* the average of its trades. off: ns from the start of the cell */
    float buy, sell, scale;
};

/* The book every CHECKPOINT events, so going back in time replays a little, not everything. */
#define CHECKPOINT 32768
struct checkpoint {
    size_t cursor;
    int64_t clock;
    size_t n[2];
    int32_t *at[2];             /* nonzero levels: slot and size, by side */
    float *size[2];
};

/* Columns lo..hi, none when lo > hi. */
struct span { int64_t lo, hi; };

/* A heatmap: one pixel column per dt, one row per dp. Columns are a ring (column k lives in
 * slot k % w), so time moving on only draws the newest one. It keeps 3x the rows shown, so
 * scrolling up and down moves `view` and redraws nothing.
 *
 * Liquidity is summed in bands: a round number of ticks (1, 2, 5, 10, 20, 50...), always a few
 * rows tall. Zoomed out they cover more, so levels add up to something you can see instead of
 * each being a line of its own. */
struct heat {
    int w, h, hb;               /* columns, rows shown, rows kept */
    int64_t dt;                 /* ns per column */
    double top, dp;             /* price at row 0 of what's kept, price per row: heat_zoom sets it */
    int view;                   /* the row at the top of the screen */
    int64_t band;               /* ticks a band covers */
    int px, min_px, nb;         /* rows a band is tall, the least that can be, bands kept */
    float ref;                  /* this much liquidity is full colour */
    int64_t ref_band;           /* the band ref was taken at: twice as tall holds about twice as much */
    float *cell;                /* liquidity: a float per band, hb apart per slot */
    uint8_t *pix;               /* the same, coloured: hb rows of w RGB pixels */
    uint8_t *comp;              /* what's drawn: pix, best bid/ask lines and trades. Same layout */
    float dot;                  /* trade dot size, px */
    struct span dirty[2];       /* columns comp is out of date for: going back changes both edges */
    int all_dirty;
    double *best_px[2];         /* best bid / ask per slot, NAN when none */
    int64_t *slot_k;            /* which column each slot holds */
    /* A column starts as a copy of the one before: only bands whose levels changed get summed
     * again. prev is that column's slot, -1 when the next one has to sum every band. */
    int64_t prev, b0;           /* and the ladder slot its first band ended at */
    int *changed;               /* bands changed since, each once */
    uint8_t *is_changed;
    int nchanged;
    int bulk;                   /* rebuilding: colour it all at the end, once */
    int64_t k;                  /* the newest column */
    struct trade *tr;           /* every trade on the tape: tr[tr0..ntr) */
    size_t tr0, ntr, tr_cap, looked;            /* looked: how many events were searched for them */
    uint32_t dropped;           /* events the tape lost off its start, ever */
    struct dot *dots;           /* bubbles, by cell */
    size_t ndots, dots_cap, dot_lo, dot_hi;     /* made of the trades dot_lo..dot_hi-1, from tr0 */
    int cell_w;                 /* the grid: columns, and ticks */
    int64_t cell_t;
    struct ladder book;         /* the book at `clock` */
    size_t cursor;              /* next tape event */
    int64_t clock;              /* newest ts applied, so "mostly ascending" never goes back */
    int stale;                  /* went back: that's before the newest column */
    struct checkpoint *cp;
    size_t ncp, cp_cap;
    struct heat *helper;        /* rebuilding on more cores: each with its own book */
    int helping;
};

int heat_init(struct heat *h, double tick);
void heat_free(struct heat *h);
int heat_resize(struct heat *h, int w, int rows);
/* Show up to column `end` (the right edge), from tape[0..n). Forward is incremental, back
 * starts from a checkpoint. 1 if anything changed. */
int heat_goto(struct heat *h, const struct tape *t, size_t n, int64_t end);
/* The same from scratch: after zooming, or when the price leaves the rows kept. */
void heat_rebuild(struct heat *h, const struct tape *t, size_t n, int64_t end);
/* The tape is about to lose its start: up to `most` events. How many it can lose, which ends
 * at a checkpoint, so that one is where it all starts now. tape_trim them right after. */
size_t heat_trim(struct heat *h, size_t most);
/* The tape is about to change from event n on. Needs a rebuild. */
void heat_cut(struct heat *h, size_t n);
/* The nearest price per row to `dp` that makes a band a whole number of rows, and heat_zoom to
 * go there. That needs a heat_center after it. */
double heat_snap(const struct heat *h, double dp, int64_t *band, int *px);
void heat_zoom(struct heat *h, double dp);
/* Keep `price` in the middle of what's kept, view in the middle of that. Needs a rebuild. */
void heat_center(struct heat *h, double price);
double heat_mid(const struct heat *h);
/* Lowest bid and highest ask on screen. 0 if there's nothing. */
int heat_range(const struct heat *h, double *lo, double *hi);
/* What's at column k: the liquidity in the band at `row` (*side is where the book had it), and
 * the trade drawn there. 0 and NULL when there's nothing. */
float heat_level_at(const struct heat *h, int64_t k, int row, int *side);
const struct dot *heat_dot_at(const struct heat *h, int64_t k, int row);
/* What the newest column has in bands i..i+n-1: bids and asks. */
void heat_sizes(const struct heat *h, int i, int n, float side[2]);
/* New colour scale if it's off by enough to see. 1 if it changed (everything got recoloured). */
int heat_set_ref(struct heat *h, float ref);
float heat_sample_ref(const struct heat *h);
/* Steps from the usual contrast: up, and only a lot of liquidity stands out. Down, thin levels do too. */
void heat_contrast(struct heat *h, int steps);
/* The colours, quiet (0) to busy (1). Liquidity of ref and more is the 1 end. */
void heat_palette(float x, uint8_t rgb[3]);
/* Bring comp up to date. 0: nothing changed, 1: the columns in `what` did, 2: all of it did. */
int heat_compose(struct heat *h, struct span what[2]);

/* What a screen shows: the price at the top, the time at the right edge, and what a pixel is. */
struct cam { double top, dp, right, dt; };

/* The best bid and ask and the trades of the columns on screen, to draw them at any zoom:
 * stretching a picture of them would squash the dots. */
struct marks {
    int w;
    int64_t k, dt;              /* the newest column, ns per column */
    float dot;
    int cell_w;
    double *best[2];           /* w columns, oldest first */
    struct dot *dots;
    size_t n, cap;
};
void marks_take(struct marks *m, const struct heat *h);
void marks_free(struct marks *m);
/* Draw them as c sees them, columns x0..x0+tw of a w x h screen, over RGBA pixels. Leaves out
 * the time that `but` covers. *lo..*hi grow to the rows drawn on. */
void marks_draw(const struct marks *m, const struct marks *but, const struct cam *c, int w, int h, int x0, int tw,
                uint8_t *px, int *lo, int *hi);
