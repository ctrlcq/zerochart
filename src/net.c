#define _GNU_SOURCE
#include "net.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

#define PATIENCE 3      /* s without an answer while connecting or in a GET: nobody's there */

static SSL_CTX *ctx;

static int tls_init(void) {
    if (ctx) return 0;
    setenv("RES_OPTIONS", "timeout:2 attempts:1", 0);   /* looking up a name with dead DNS: 5 s, not 28 */
    ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return -1;
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    return SSL_CTX_set_default_verify_paths(ctx) == 1 ? 0 : -1;
}

int conn_open(struct conn *c, const char *host, const char *port) {
    memset(c, 0, sizeof *c);
    c->fd = -1;
    if (tls_init()) return -1;

    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *res, *ai;
    if (getaddrinfo(host, port, &hints, &res)) return -1;
    int silent = -1;            /* no answer from one IPv4 address: the others won't either. Same for IPv6 */
    for (ai = res; ai; ai = ai->ai_next) {
        if (ai->ai_family == silent) continue;
        c->fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (c->fd < 0) continue;
        struct timeval most = { .tv_sec = PATIENCE };
        setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO, &most, sizeof most);     /* connect too */
        setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &most, sizeof most);
        if (!connect(c->fd, ai->ai_addr, ai->ai_addrlen)) break;
        if (errno == EINPROGRESS) silent = ai->ai_family;
        close(c->fd);
        c->fd = -1;
    }
    freeaddrinfo(res);
    if (c->fd < 0) return -1;
    int one = 1;
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

    c->ssl = SSL_new(ctx);
    if (!c->ssl) { conn_close(c); return -1; }
#if OPENSSL_VERSION_NUMBER >= 0x40000000L
    int named = SSL_set1_dnsname(c->ssl, host);
#else
    int named = SSL_set1_host(c->ssl, host);
#endif
    if (!named || !SSL_set_tlsext_host_name(c->ssl, host) || !SSL_set_fd(c->ssl, c->fd) ||
        SSL_connect(c->ssl) != 1) {
        ERR_print_errors_fp(stderr);
        conn_close(c);
        return -1;
    }
    c->cap = 1 << 16;
    c->buf = malloc(c->cap);
    return c->buf ? 0 : -1;
}

void conn_close(struct conn *c) {
    if (c->ssl) { SSL_shutdown(c->ssl); SSL_free(c->ssl); }
    if (c->fd >= 0) close(c->fd);
    free(c->buf);
    free(c->frag);
    memset(c, 0, sizeof *c);
    c->fd = -1;
}

static int send_all(struct conn *c, const void *p, size_t n) {
    while (n) {
        int w = SSL_write(c->ssl, p, (int)n);
        if (w <= 0) return -1;      /* also when it doesn't fit: it's all tiny, so nobody's been reading */
        p = (const char *)p + w;
        n -= w;
    }
    return 0;
}

/* Until at least `need` unused bytes are buffered. 1: not there yet (non-blocking), -1: gone. */
static int fill(struct conn *c, size_t need) {
    if (c->len - c->off >= need) return 0;
    if (c->off) {
        memmove(c->buf, c->buf + c->off, c->len - c->off);
        c->len -= c->off;
        c->off = 0;
    }
    if (need > c->cap) {
        size_t cap = c->cap;
        while (cap < need) cap *= 2;
        char *b = realloc(c->buf, cap);
        if (!b) return -1;
        c->buf = b;
        c->cap = cap;
    }
    while (c->len < need) {
        int r = SSL_read(c->ssl, c->buf + c->len, (int)(c->cap - c->len));
        if (r <= 0) {
            int e = SSL_get_error(c->ssl, r);
            return e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE ? 1 : -1;
        }
        c->len += r;
    }
    return 0;
}

/* Through the end of the http headers. Returns the header length. */
static ssize_t read_headers(struct conn *c) {
    for (size_t need = 1;; need = c->len - c->off + 1) {
        if (fill(c, need)) return -1;
        char *end = memmem(c->buf + c->off, c->len - c->off, "\r\n\r\n", 4);
        if (end) return end + 4 - (c->buf + c->off);
        if (c->len - c->off > 1 << 16) return -1;
    }
}

char *https_get(const char *host, const char *path, size_t *out_len) {
    struct conn c;
    if (conn_open(&c, host, HTTPS_PORT)) return NULL;
    char req[1024];
    int n = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: zqd\r\nConnection: close\r\n\r\n",
                     path, host);
    char *body = NULL;
    ssize_t hl;
    if (n >= (int)sizeof req || send_all(&c, req, n) || (hl = read_headers(&c)) < 0) goto out;

    char *h = c.buf + c.off;
    if (strncmp(h, "HTTP/1.1 200", 12)) goto out;
    int chunked = memmem(h, hl, "chunked", 7) != NULL;
    char *cl = memmem(h, hl, "\r\nContent-Length:", 17);
    if (!cl) cl = memmem(h, hl, "\r\ncontent-length:", 17);
    c.off += hl;

    size_t len = 0, cap = 1 << 16;
    body = malloc(cap);
    if (!body) goto out;
    if (cl && !chunked) {
        size_t want = strtoull(cl + 17, NULL, 10);
        if (fill(&c, want)) { free(body); body = NULL; goto out; }
        if (want + 1 > cap) body = realloc(body, cap = want + 1);
        memcpy(body, c.buf + c.off, want);
        len = want;
    } else if (chunked) {
        for (;;) {
            ssize_t line = 0;
            for (size_t need = 1;; need = c.len - c.off + 1) {
                if (fill(&c, need)) { free(body); body = NULL; goto out; }
                char *e = memmem(c.buf + c.off, c.len - c.off, "\r\n", 2);
                if (e) { line = e - (c.buf + c.off); break; }
            }
            size_t sz = strtoull(c.buf + c.off, NULL, 16);
            c.off += line + 2;
            if (!sz) break;
            if (fill(&c, sz + 2)) { free(body); body = NULL; goto out; }
            if (len + sz + 1 > cap) {
                while (len + sz + 1 > cap) cap *= 2;
                body = realloc(body, cap);
            }
            memcpy(body + len, c.buf + c.off, sz);
            len += sz;
            c.off += sz + 2;
        }
    } else {
        free(body);
        body = NULL;
        goto out;
    }
    body[len] = 0;
    if (out_len) *out_len = len;
out:
    conn_close(&c);
    return body;
}

static void base64(const uint8_t *s, size_t n, char *out) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = s[i] << 16 | (i + 1 < n ? s[i + 1] << 8 : 0) | (i + 2 < n ? s[i + 2] : 0);
        *out++ = T[v >> 18];
        *out++ = T[v >> 12 & 63];
        *out++ = i + 1 < n ? T[v >> 6 & 63] : '=';
        *out++ = i + 2 < n ? T[v & 63] : '=';
    }
    *out = 0;
}

int ws_open(struct conn *c, const char *host, const char *port, const char *path) {
    if (conn_open(c, host, port)) return -1;
    uint8_t key[16];
    char key64[32], req[1024];
    if (getrandom(key, sizeof key, 0) != sizeof key) goto fail;
    base64(key, sizeof key, key64);
    int n = snprintf(req, sizeof req,
                     "GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n",
                     path, host, key64);
    ssize_t hl;
    if (n >= (int)sizeof req || send_all(c, req, n) || (hl = read_headers(c)) < 0) goto fail;
    if (strncmp(c->buf + c->off, "HTTP/1.1 101", 12)) goto fail;
    c->off += hl;
    return 0;
fail:
    conn_close(c);
    return -1;
}

/* Client frames have to be masked. */
static int ws_send(struct conn *c, int opcode, const void *data, size_t n) {
    uint8_t f[14 + 125];
    if (n > 125) return -1;
    uint8_t mask[4];
    if (getrandom(mask, 4, 0) != 4) return -1;
    f[0] = 0x80 | opcode;
    f[1] = 0x80 | (uint8_t)n;
    memcpy(f + 2, mask, 4);
    for (size_t i = 0; i < n; i++) f[6 + i] = ((const uint8_t *)data)[i] ^ mask[i & 3];
    return send_all(c, f, 6 + n);
}

int ws_ping(struct conn *c) { return ws_send(c, 9, NULL, 0); }

void conn_nonblock(struct conn *c) { fcntl(c->fd, F_SETFL, fcntl(c->fd, F_GETFL) | O_NONBLOCK); }

/* A frame is only taken out of the buffer once all of it is there, so "not yet" (1)
 * can happen anywhere in here and the next call just starts the frame over. */
int ws_read(struct conn *c, const char **msg, size_t *len) {
    for (;;) {
        int r;
        if ((r = fill(c, 2))) return r;
        uint8_t *h = (uint8_t *)c->buf + c->off;
        int fin = h[0] >> 7, op = h[0] & 15, masked = h[1] >> 7;
        size_t n = h[1] & 127, hl = 2;
        if (n == 126) {
            if ((r = fill(c, 4))) return r;
            h = (uint8_t *)c->buf + c->off;
            n = (size_t)h[2] << 8 | h[3];
            hl = 4;
        } else if (n == 127) {
            if ((r = fill(c, 10))) return r;
            h = (uint8_t *)c->buf + c->off;
            n = 0;
            for (int i = 2; i < 10; i++) n = n << 8 | h[i];
            hl = 10;
        }
        if (masked || n > 1u << 28) return -1;              /* servers don't mask */
        if ((r = fill(c, hl + n))) return r;
        char *p = c->buf + c->off + hl;
        c->off += hl + n;

        if (op == 9) { if (ws_send(c, 10, p, n)) return -1; continue; }   /* ping */
        if (op == 10) continue;
        if (op == 8) return -1;

        if (fin && op != 0 && !c->frag_len) { *msg = p; *len = n; return 0; }
        if (c->frag_len + n > c->frag_cap) {
            size_t cap = c->frag_cap ? c->frag_cap : 1 << 16;
            while (cap < c->frag_len + n) cap *= 2;
            char *f = realloc(c->frag, cap);
            if (!f) return -1;
            c->frag = f;
            c->frag_cap = cap;
        }
        memcpy(c->frag + c->frag_len, p, n);
        c->frag_len += n;
        if (fin) {
            *msg = c->frag;
            *len = c->frag_len;
            c->frag_len = 0;
            return 0;
        }
    }
}
