#pragma once
#include <stddef.h>
#include <stdint.h>

#include "book.h"
#include "net.h"
#include "zq.h"

enum { MSG_NONE, MSG_DEPTH, MSG_TRADE };
enum { NEED_SNAPSHOT, SNAPSHOT_PENDING, LIVE };

struct binance {
    char symbol[32], stream[48];
    struct conn ws;
    struct book book;
    uint64_t last_u;        /* last update id in the book */
    int state;
    int64_t last_ts;
    double floor_bid, ceil_ask;     /* the snapshot's deepest levels. Past them the book is incomplete */

    struct zq_event *ev;    /* what the last step made */
    size_t nev, ev_cap;

    /* about the last message, for the stats and the check */
    int kind;
    int64_t exch_ts;
    uint64_t first_u, final_u;
    double *touched[2];
    size_t ntouched[2], touched_cap;

    uint64_t resyncs, dropped, backwards;
};

/* Depth's SymbolInfo, as JSON. 0 on success. */
int binance_symbol_json(const char *symbol, char *out, size_t cap);

int binance_open(struct binance *b, const char *symbol);
void binance_close(struct binance *b);
/* Handle one ws message. The events it made are b->ev[0..b->nev). -1: resync failed. */
int binance_handle(struct binance *b, const char *msg, size_t len);
/* The book without waiting for something in it to change: for a coin where that takes minutes. One
 * try. The events are in b->ev like after a message, ts is our own clock. -1: no book. */
int binance_quiet_book(struct binance *b, int64_t ts);
/* The book as events: an R, then every level, all SNAPSHOT. */
size_t binance_snapshot_events(struct binance *b, int64_t ts);

/* The REST book, for checking ours against it. */
struct rest_book {
    uint64_t last_id;
    double *px[2], *sz[2];
    size_t n[2];
};
int binance_rest_book(const char *symbol, struct rest_book *rb);
void rest_book_free(struct rest_book *rb);

double parse_decimal(const char *p, const char **end);
