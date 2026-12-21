#define _GNU_SOURCE
#include "serve.h"

#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define MAX_QUEUE (16u << 20)   /* a client this far behind is dropped */
#define PIECE 2048              /* events of history at a time (64 KB), so live never waits long */
#define STALLED 30000000000     /* ns. Asked for history but isn't reading it: dropped too */

static int64_t now(clockid_t clock) {
    struct timespec t;
    clock_gettime(clock, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

int serve_open(struct server *s, int epfd, const char *addr, const char *port) {
    s->epfd = epfd;
    s->listen_fd = -1;
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_PASSIVE }, *res;
    if (getaddrinfo(addr, port, &hints, &res)) return -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) continue;
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);     /* restart without waiting */
        if (!bind(fd, ai->ai_addr, ai->ai_addrlen) && !listen(fd, 128)) {
            s->listen_fd = fd;
            break;
        }
        close(fd);
    }
    freeaddrinfo(res);
    if (s->listen_fd < 0) return -1;
    struct epoll_event e = { .events = EPOLLIN, .data.ptr = &s->listen_fd };
    return epoll_ctl(epfd, EPOLL_CTL_ADD, s->listen_fd, &e);
}

static void want_out(struct server *s, struct client *c, int on) {
    struct epoll_event e = { .events = EPOLLIN | (on ? EPOLLOUT : 0), .data.ptr = c };
    epoll_ctl(s->epfd, EPOLL_CTL_MOD, c->fd, &e);
}

static void queue(struct server *s, struct client *c, const char *p, size_t n) {
    size_t queued = c->out_len - c->out_off;
    if (queued + n > MAX_QUEUE) {
        c->dead = 1;
        s->too_slow++;
        return;
    }
    if (c->out_len + n > c->out_cap) {
        if (queued) memmove(c->out, c->out + c->out_off, queued);
        c->out_off = 0;
        c->out_len = queued;
        if (queued + n > c->out_cap) {
            size_t cap = c->out_cap ? c->out_cap : 1 << 16;
            while (cap < queued + n) cap *= 2;
            char *o = realloc(c->out, cap);
            if (!o) { c->dead = 1; return; }
            c->out = o;
            c->out_cap = cap;
        }
    }
    memcpy(c->out + c->out_len, p, n);
    c->out_len += n;
}

/* Straight to the kernel when nothing's queued (the normal case), else onto the queue. */
static void send_to(struct server *s, struct client *c, const char *p, size_t n) {
    if (c->dead) return;
    if (c->out_off == c->out_len) {
        ssize_t w = send(c->fd, p, n, MSG_NOSIGNAL);
        if (w == (ssize_t)n) return;
        if (w < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) { c->dead = 1; return; }
            w = 0;
        }
        p += w;
        n -= (size_t)w;
        c->out_off = c->out_len = 0;
        want_out(s, c, 1);
    }
    queue(s, c, p, n);
}

static void read_from(struct client *c, struct seg *g, size_t at) {
    if (c->seg) c->seg->readers--;
    if (g) g->readers++;
    c->seg = g;
    c->at = at;
}

/* The next piece of history, straight from where it's kept. Getting to the end means having
 * everything up to seq, so the client is live from the next message on. */
static void send_past(struct server *s, struct client *c) {
    struct seg *g = c->seg;
    size_t k = g->n - c->at < PIECE ? g->n - c->at : PIECE;
    struct zq_frame h = { ZQ_HISTORY, ZQ_VERSION, 0, (uint32_t)k, s->seq, 0, now(CLOCK_REALTIME) };
    struct iovec v[2] = { { &h, sizeof h }, { g->ev + c->at, k * sizeof *g->ev } };
    struct msghdr m = { .msg_iov = v, .msg_iovlen = 2 };
    ssize_t w = sendmsg(c->fd, &m, MSG_NOSIGNAL);
    if (w < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) c->dead = 1;
        return;
    }
    c->moved_at = now(CLOCK_MONOTONIC);
    c->out_off = c->out_len = 0;
    size_t took = (size_t)w;
    for (int i = 0; i < 2; i++) {               /* what the kernel wouldn't take */
        size_t t = took < v[i].iov_len ? took : v[i].iov_len;
        if (t < v[i].iov_len) queue(s, c, (char *)v[i].iov_base + t, v[i].iov_len - t);
        took -= t;
    }
    c->at += k;
    while (c->seg && c->at == c->seg->n) {
        g = c->seg->next;
        read_from(c, g, g ? g->skip : 0);
    }
}

static void flush(struct server *s, struct client *c) {
    while (c->out_off < c->out_len) {
        ssize_t w = send(c->fd, c->out + c->out_off, c->out_len - c->out_off, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) c->dead = 1;
            return;
        }
        c->out_off += (size_t)w;
        c->moved_at = now(CLOCK_MONOTONIC);
    }
    if (c->seg) send_past(s, c);
    else want_out(s, c, 0);
}

static size_t build(struct server *s, int type, uint32_t count, const void *payload, size_t len, int64_t ts_recv) {
    if (32 + len > s->frame_cap) {
        size_t cap = s->frame_cap ? s->frame_cap : 1 << 16;
        while (cap < 32 + len) cap *= 2;
        char *f = realloc(s->frame, cap);
        if (!f) return 0;
        s->frame = f;
        s->frame_cap = cap;
    }
    struct zq_frame h = { type, ZQ_VERSION, 0, count, s->seq, ts_recv, now(CLOCK_REALTIME) };
    memcpy(s->frame, &h, 32);
    if (len) memcpy(s->frame + 32, payload, len);
    return 32 + len;
}

static void send_error(struct server *s, struct client *c, const char *msg) {
    size_t len = strlen(msg), n = build(s, ZQ_ERROR, (uint32_t)len, msg, len, now(CLOCK_REALTIME));
    if (n) send_to(s, c, s->frame, n);
}

static void subscribe(struct server *s, struct client *c, double history) {
    if (c->subscribed) return;
    c->subscribed = 1;
    size_t len = strlen(s->json), n = build(s, ZQ_SYMBOL, (uint32_t)len, s->json, len, now(CLOCK_REALTIME));
    if (n) send_to(s, c, s->frame, n);
    if (history > 0 && s->past) {
        int64_t back = (int64_t)((history < 1e9 ? history : 1e9) * 1e9);
        read_from(c, past_from(s->past, now(CLOCK_REALTIME) - back), 0);
        if (c->seg) {
            c->moved_at = now(CLOCK_MONOTONIC);
            want_out(s, c, 1);                  /* flush sends it, a piece at a time */
            return;
        }
    }
    const struct zq_event *ev;
    size_t k = s->snapshot(s->ctx, &ev);
    if (k && (n = build(s, ZQ_EVENTS, (uint32_t)k, ev, k * sizeof *ev, now(CLOCK_REALTIME)))) send_to(s, c, s->frame, n);
}

/* {"op": "sub", "symbols": ["binance:BTCUSDT"], "history": 3600}. Tiny on purpose: one shape. */
static const char *value_of(const char *p, const char *key) {
    size_t k = strlen(key);
    for (p = strchr(p, '"'); p; p = strchr(p + 1, '"')) {
        if (strncmp(p + 1, key, k) || p[k + 1] != '"') continue;
        p += k + 2;
        while (isspace((unsigned char)*p)) p++;
        if (*p++ != ':') return NULL;
        while (isspace((unsigned char)*p)) p++;
        return p;
    }
    return NULL;
}

static void line(struct server *s, struct client *c, char *l) {
    const char *op = value_of(l, "op"), *sym = value_of(l, "symbols"), *hist = value_of(l, "history");
    int sub = op && !strncmp(op, "\"sub\"", 5), unsub = op && !strncmp(op, "\"unsub\"", 7);
    if ((!sub && !unsub) || !sym || *sym != '[') {
        send_error(s, c, "expected {\"op\": \"sub\" or \"unsub\", \"symbols\": [...]}");
        return;
    }
    for (const char *p = sym + 1; *p && *p != ']';) {
        if (*p != '"') { p++; continue; }
        const char *end = strchr(p + 1, '"');
        if (!end) break;
        size_t len = (size_t)(end - p - 1);
        if (len == strlen(s->name) && !strncasecmp(p + 1, s->name, len)) {
            if (sub) subscribe(s, c, hist ? strtod(hist, NULL) : 0);
            else c->subscribed = 0, read_from(c, NULL, 0);
        } else {
            char msg[160];
            snprintf(msg, sizeof msg, "unknown symbol: %.*s (this relay has %s)", (int)(len > 64 ? 64 : len), p + 1, s->name);
            send_error(s, c, msg);
        }
        p = end + 1;
    }
}

static void readable(struct server *s, struct client *c) {
    for (;;) {
        ssize_t r = recv(c->fd, c->in + c->in_len, sizeof c->in - 1 - c->in_len, 0);
        if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) { c->dead = 1; return; }
        if (r < 0) return;
        c->in_len += (size_t)r;
        c->in[c->in_len] = 0;
        char *start = c->in, *nl;
        while ((nl = memchr(start, '\n', c->in_len - (size_t)(start - c->in)))) {
            *nl = 0;
            line(s, c, start);
            start = nl + 1;
        }
        c->in_len -= (size_t)(start - c->in);
        memmove(c->in, start, c->in_len);
        if (c->in_len == sizeof c->in - 1) {
            send_error(s, c, "line too long");
            c->dead = 1;
            return;
        }
    }
}

static void accept_all(struct server *s) {
    for (;;) {
        int fd = accept4(s->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) return;
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        struct client *c = calloc(1, sizeof *c);
        if (!c || (s->n == s->cap && !(s->c = realloc(s->c, (s->cap = s->cap ? s->cap * 2 : 16) * sizeof *s->c)))) {
            free(c);
            close(fd);
            continue;
        }
        c->fd = fd;
        struct epoll_event e = { .events = EPOLLIN, .data.ptr = c };
        epoll_ctl(s->epfd, EPOLL_CTL_ADD, fd, &e);
        s->c[s->n++] = c;
        s->clients_total++;
    }
}

/* Only between epoll batches: a later event in the same batch can still point at a client. */
void serve_reap(struct server *s) {
    for (size_t i = 0; i < s->n;) {
        struct client *c = s->c[i];
        if (c->seg && now(CLOCK_MONOTONIC) - c->moved_at > STALLED) c->dead = 1, s->too_slow++;
        if (!c->dead) { i++; continue; }
        read_from(c, NULL, 0);
        close(c->fd);           /* also takes it out of epoll */
        free(c->out);
        free(c);
        s->c[i] = s->c[--s->n];
    }
}

void serve_ready(struct server *s, void *tag, uint32_t events) {
    if (tag == &s->listen_fd) { accept_all(s); return; }
    struct client *c = tag;
    if (c->dead) return;
    if (events & (EPOLLERR | EPOLLHUP)) c->dead = 1;
    if (events & EPOLLIN) readable(s, c);
    if (events & EPOLLOUT && !c->dead) flush(s, c);
}

void serve_events(struct server *s, const struct zq_event *ev, size_t n, int64_t ts_recv) {
    if (!n) return;
    s->seq++;
    if (!s->n) return;
    size_t len = build(s, ZQ_EVENTS, (uint32_t)n, ev, n * sizeof *ev, ts_recv);
    for (size_t i = 0; i < s->n; i++)
        if (s->c[i]->subscribed && !s->c[i]->seg) send_to(s, s->c[i], s->frame, len);
    s->last_frame = now(CLOCK_MONOTONIC);
}

void serve_tick(struct server *s, int64_t now_mono) {
    if (now_mono - s->last_frame < 1000000000) return;
    s->last_frame = now_mono;
    size_t len = build(s, ZQ_HEARTBEAT, 0, NULL, 0, s->heard ? s->heard : now(CLOCK_REALTIME));
    for (size_t i = 0; i < s->n; i++)
        if (s->c[i]->subscribed && !s->c[i]->seg) send_to(s, s->c[i], s->frame, len);
}

size_t serve_subscribers(const struct server *s) {
    size_t k = 0;
    for (size_t i = 0; i < s->n; i++) k += s->c[i]->subscribed;
    return k;
}

void serve_close(struct server *s) {
    for (size_t i = 0; i < s->n; i++) s->c[i]->dead = 1;
    serve_reap(s);
    free(s->c);
    free(s->frame);
    if (s->listen_fd >= 0) close(s->listen_fd);
}
