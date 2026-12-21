#pragma once
#include <stddef.h>
#include <stdint.h>

#include "past.h"
#include "zq.h"

struct client {
    int fd, subscribed, dead;
    char in[4096];              /* what they sent, until a whole line is there */
    size_t in_len;
    char *out;                  /* what the kernel wouldn't take yet: out[off..len) */
    size_t out_off, out_len, out_cap;
    struct seg *seg;            /* getting history: seg->ev[at] is next. NULL: live */
    size_t at;
    int64_t moved_at;           /* when it last took some of it */
};

struct server {
    int epfd, listen_fd;
    const char *name, *json;    /* "binance:BTCUSDT", its SymbolInfo */
    uint64_t seq;
    int64_t last_frame;
    int64_t heard;              /* when the exchange last said anything, for the heartbeats. 0: always just now */
    struct client **c;
    size_t n, cap;
    char *frame;                /* built once, sent to everyone */
    size_t frame_cap;
    /* The whole book as events for someone who just subscribed, or 0 if there's no book yet
     * (then they get it with the next R). */
    size_t (*snapshot)(void *ctx, const struct zq_event **ev);
    void *ctx;
    const struct past *past;    /* NULL: no history */
    uint64_t clients_total, too_slow;
};

int serve_open(struct server *s, int epfd, const char *addr, const char *port);
void serve_close(struct server *s);
/* Something happened on one of our fds. tag is the epoll data pointer. */
void serve_ready(struct server *s, void *tag, uint32_t events);
/* Send events from one exchange message to every subscriber. Whoever is still getting history
 * finds them there instead: past_add them before the next serve_ready. */
void serve_events(struct server *s, const struct zq_event *ev, size_t n, int64_t ts_recv);
/* Heartbeats. Call at least once a second. */
void serve_tick(struct server *s, int64_t now_mono);
size_t serve_subscribers(const struct server *s);
/* Frees clients that died. Only between epoll batches. */
void serve_reap(struct server *s);
