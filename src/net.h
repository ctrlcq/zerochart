#pragma once
#include <stddef.h>
#include <sys/types.h>

typedef struct ssl_st SSL;

#ifndef HTTPS_PORT
#define HTTPS_PORT "443"
#endif

struct conn {
    int fd;
    SSL *ssl;
    char *buf;          /* bytes read but not used yet: buf[off..len) */
    size_t off, len, cap;
    char *frag;         /* a fragmented ws message being put together */
    size_t frag_len, frag_cap;
};

int conn_open(struct conn *c, const char *host, const char *port);
void conn_close(struct conn *c);

/* Body of an https GET, malloc'd and 0-terminated, or NULL. */
char *https_get(const char *host, const char *path, size_t *len);

int ws_open(struct conn *c, const char *host, const char *port, const char *path);
/* Whoever's there has to answer. ws_read doesn't return the answer, but it does arrive. */
int ws_ping(struct conn *c);
/* From here on ws_read returns 1 instead of waiting. */
void conn_nonblock(struct conn *c);
/* Next text or binary message, answering pings on the way. The pointer is valid until
 * the next call. 0: a message, 1: nothing complete yet (non-blocking), -1: the connection is gone. */
int ws_read(struct conn *c, const char **msg, size_t *len);
