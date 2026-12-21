#define _GNU_SOURCE
#include "term.h"

#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static struct termios saved;

static void shm_name(const struct term *t, char *name) { snprintf(name, 64, "/zc-%d-%u", (int)getpid(), t->frame); }

static void put(struct term *t, const void *p, size_t n) {
    if (t->out_len + n > t->out_cap) {
        size_t cap = t->out_cap ? t->out_cap : 1 << 16;
        while (cap < t->out_len + n) cap *= 2;
        char *o = realloc(t->out, cap);
        if (!o) return;
        t->out = o;
        t->out_cap = cap;
    }
    memcpy(t->out + t->out_len, p, n);
    t->out_len += n;
}

void term_printf(struct term *t, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0) put(t, buf, (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1);
}

void term_flush(struct term *t) {
    for (size_t off = 0; off < t->out_len;) {
        ssize_t w = write(1, t->out + off, t->out_len - off);
        if (w <= 0) break;
        off += (size_t)w;
    }
    t->out_len = 0;
}

static size_t base64(const uint8_t *s, size_t n, char *out) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *o = out;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)s[i] << 16 | (i + 1 < n ? s[i + 1] << 8 : 0) | (i + 2 < n ? s[i + 2] : 0);
        *o++ = T[v >> 18];
        *o++ = T[v >> 12 & 63];
        *o++ = i + 1 < n ? T[v >> 6 & 63] : '=';
        *o++ = i + 2 < n ? T[v & 63] : '=';
    }
    return (size_t)(o - out);
}

void term_size(struct term *t) {
    struct winsize ws = { 0 };
    ioctl(1, TIOCGWINSZ, &ws);
    t->cols = ws.ws_col ? ws.ws_col : 80;
    t->rows = ws.ws_row ? ws.ws_row : 24;
    t->cell_w = ws.ws_xpixel ? ws.ws_xpixel / t->cols : 0;
    t->cell_h = ws.ws_ypixel ? ws.ws_ypixel / t->rows : 0;
}

/* Ask about both ways of sending pixels, then DA1, which every terminal answers. Whatever
 * replies came before DA1's is what it supports. */
static int detect(struct term *t) {
    if (!t->cell_w || !t->cell_h) return GFX_NONE;
    char name[64], b64[128];
    snprintf(name, sizeof name, "/zc-probe-%d", (int)getpid());
    int fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
    if (fd >= 0) {
        if (ftruncate(fd, 3) || write(fd, "\0\0\0", 3) != 3) { /* the probe just fails */ }
        close(fd);
    }
    b64[base64((const uint8_t *)name, strlen(name), b64)] = 0;
    term_printf(t, "\033_Gi=31,s=1,v=1,a=q,t=s,f=24;%s\033\\\033_Gi=32,s=1,v=1,a=q,t=d,f=24;AAAA\033\\\033[c", b64);
    term_flush(t);

    char r[512];
    size_t n = 0;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        struct pollfd p = { 0, POLLIN, 0 };
        if (poll(&p, 1, 500) <= 0) break;
        ssize_t k = read(0, r + n, sizeof r - 1 - n);
        if (k <= 0) break;
        n += (size_t)k;
        r[n] = 0;
        char *da = strstr(r, "\033[?");
        if (da && strchr(da, 'c')) break;
        if (n == sizeof r - 1) break;
    }
    shm_unlink(name);            /* if the terminal read it, it's gone already */
    if (strstr(r, "i=31;OK")) return GFX_SHM;
    if (strstr(r, "i=32;OK")) return GFX_DIRECT;
    return GFX_NONE;
}

int term_open(struct term *t) {
    memset(t, 0, sizeof *t);
    if (!isatty(0) || !isatty(1) || tcgetattr(0, &saved)) return -1;
    struct termios raw = saved;
    raw.c_iflag &= ~(unsigned)(IXON | ICRNL | BRKINT | INPCK | ISTRIP);
    raw.c_lflag &= ~(unsigned)(ECHO | ICANON | ISIG | IEXTEN);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    tcsetattr(0, TCSAFLUSH, &raw);
    term_size(t);
    t->gfx = getenv("ZC_CELLS") ? GFX_NONE : detect(t);
    term_printf(t, "\033[?1049h\033[?25l\033[2J");    /* own screen, no cursor */
    term_flush(t);
    return 0;
}

void term_close(struct term *t) {
    if (t->gfx) term_printf(t, "\033_Ga=d,d=I,i=1\033\\");
    term_printf(t, "\033[0m\033[?25h\033[?1049l");
    term_flush(t);
    tcsetattr(0, TCSAFLUSH, &saved);
    if (t->gfx == GFX_SHM && t->canvas) {         /* prepared, never sent: nobody else will delete it */
        char name[64];
        shm_name(t, name);
        munmap(t->canvas, t->canvas_cap);
        shm_unlink(name);
    } else {
        free(t->canvas);
    }
    free(t->out);
}

/* A fresh shared memory object, its pages already faulted in so drawing never waits on the kernel. */
static int shm_make(struct term *t, size_t need) {
    char name[64];
    t->frame++;
    shm_name(t, name);
    int fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
    if (fd >= 0 && !ftruncate(fd, (off_t)need)) {
        void *m = mmap(NULL, need, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, 0);
        close(fd);
        if (m != MAP_FAILED) {
            t->canvas = m;
            t->canvas_cap = need;
            return 0;
        }
    } else if (fd >= 0) {
        close(fd);
    }
    shm_unlink(name);
    t->canvas = NULL;
    t->canvas_cap = 0;
    return -1;
}

void term_prepare(struct term *t) {
    if (t->gfx == GFX_SHM && !t->canvas && t->cw) shm_make(t, (size_t)t->cw * t->ch * 3);
}

/* With shm every frame is a fresh shared memory object: the terminal reads it, then deletes
 * it. term_prepare makes the next one ahead of time. */
uint8_t *term_canvas(struct term *t, int w, int h) {
    size_t need = (size_t)w * h * 3;
    t->cw = w;
    t->ch = h;
    if (t->gfx == GFX_SHM) {
        if (t->canvas && t->canvas_cap == need) return t->canvas;
        if (t->canvas) {                 /* prepared for another size */
            char name[64];
            shm_name(t, name);
            munmap(t->canvas, t->canvas_cap);
            shm_unlink(name);
            t->canvas = NULL;
        }
        if (!shm_make(t, need)) return t->canvas;
        t->gfx = GFX_DIRECT;            /* shm stopped working: send the pixels instead */
    }
    if (need > t->canvas_cap) {
        free(t->canvas);
        t->canvas = malloc(need);
        t->canvas_cap = t->canvas ? need : 0;
    }
    return t->canvas;
}

static void present_cells(struct term *t) {
    const uint8_t *c = t->canvas;
    int last_fg = -1, last_bg = -1;
    for (int r = 0; r < t->ch / 2; r++) {
        term_printf(t, "\033[%d;1H", r + 1);
        for (int x = 0; x < t->cw; x++) {
            const uint8_t *top = c + ((size_t)(2 * r) * t->cw + x) * 3, *bot = top + (size_t)t->cw * 3;
            int fg = top[0] << 16 | top[1] << 8 | top[2], bg = bot[0] << 16 | bot[1] << 8 | bot[2];
            if (fg != last_fg) term_printf(t, "\033[38;2;%d;%d;%dm", top[0], top[1], top[2]);
            if (bg != last_bg) term_printf(t, "\033[48;2;%d;%d;%dm", bot[0], bot[1], bot[2]);
            last_fg = fg;
            last_bg = bg;
            put(t, "\xe2\x96\x80", 3);   /* ▀ */
        }
    }
    term_printf(t, "\033[0m");
}

void term_present(struct term *t) {
    if (!t->canvas) return;
    if (t->gfx == GFX_NONE) { present_cells(t); return; }
    if (t->gfx == GFX_SHM) {
        char name[64], b64[128];
        shm_name(t, name);
        b64[base64((const uint8_t *)name, strlen(name), b64)] = 0;
        term_printf(t, "\033[H\033_Ga=T,f=24,s=%d,v=%d,t=s,S=%zu,i=1,p=1,q=2,C=1;%s\033\\", t->cw, t->ch,
                    t->canvas_cap, b64);
        munmap(t->canvas, t->canvas_cap);
        t->canvas = NULL;
        t->canvas_cap = 0;
        return;
    }
    /* direct: base64 in chunks of 4096 */
    size_t n = (size_t)t->cw * t->ch * 3;
    char chunk[4100];
    term_printf(t, "\033[H");
    for (size_t off = 0; off < n;) {
        size_t raw = n - off > 3072 ? 3072 : n - off;
        size_t len = base64(t->canvas + off, raw, chunk);
        int first = off == 0;
        off += raw;
        if (first)
            term_printf(t, "\033_Ga=T,f=24,s=%d,v=%d,i=1,p=1,q=2,C=1,m=%d;", t->cw, t->ch, off < n);
        else
            term_printf(t, "\033_Gm=%d;", off < n);
        put(t, chunk, len);
        put(t, "\033\\", 2);
    }
}
