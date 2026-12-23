#pragma once
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "zq is little-endian, and so is this code"
#endif

enum { ZQ_A, ZQ_C, ZQ_M, ZQ_T, ZQ_F, ZQ_R };
enum { ZQ_BID, ZQ_ASK, ZQ_NONE };
enum { ZQ_SNAPSHOT = 1, ZQ_MORE = 2 };

struct zq_event {
    int64_t ts;
    double  price, size;
    uint8_t id[7];
    uint8_t bits;
};
static_assert(sizeof(struct zq_event) == 32, "");

static inline struct zq_event zq_ev(int64_t ts, int action, int side, double price, double size,
                                    uint64_t id, int flags) {
    struct zq_event e = { ts, price, size, { 0 }, (uint8_t)(action << 4 | side << 2 | flags) };
    memcpy(e.id, &id, 7);
    return e;
}
static inline int zq_action(const struct zq_event *e) { return e->bits >> 4; }
static inline int zq_side(const struct zq_event *e) { return e->bits >> 2 & 3; }
static inline int zq_flags(const struct zq_event *e) { return e->bits & 3; }
static inline uint64_t zq_id(const struct zq_event *e) {
    uint64_t id = 0;
    memcpy(&id, e->id, 7);
    return id;
}

/* The wire: every frame is this header, then its payload. */
enum { ZQ_EVENTS = 1, ZQ_SYMBOL, ZQ_HEARTBEAT, ZQ_ERROR, ZQ_HISTORY };
#define ZQ_VERSION 1            /* the format's, not the release's */
#define ZEROCHART_VERSION "0.1.1" /* zqd and zc, released together */
#define ZQ_PORT "2617"          /* z is the 26th letter, q the 17th */

struct zq_frame {
    uint8_t type, version;
    uint16_t symbol;
    uint32_t count;             /* events, or payload bytes for SYMBOL and ERROR */
    uint64_t seq;
    int64_t ts_recv, ts_send;
};
static_assert(sizeof(struct zq_frame) == 32, "");

static inline size_t zq_payload(const struct zq_frame *f) {
    return f->type == ZQ_EVENTS || f->type == ZQ_HISTORY ? (size_t)f->count * sizeof(struct zq_event)
         : f->type == ZQ_HEARTBEAT ? 0 : f->count;
}

struct zq_file {
    FILE *f;
    uint64_t count;
    int64_t first, last;
};

int zq_create(struct zq_file *z, const char *path, const char *json);
void zq_write(struct zq_file *z, const struct zq_event *ev, size_t n);
void zq_close(struct zq_file *z);

/* The whole file in memory. events point into it */
struct zq_data {
    void *map;
    size_t map_len;
    const char *json;
    size_t json_len;
    const struct zq_event *events;
    uint64_t count;
    int truncated;      /* count was 0: cut off mid-write, events counted from the size */
};
int zq_load(struct zq_data *d, const char *path);
void zq_unload(struct zq_data *d);
