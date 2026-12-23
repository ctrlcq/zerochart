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
 * replies came before DA1's is what it supports. Image 33 is there to edit it: Konsole can show
 * pictures but not change them, and a chart that stopped without saying so is worse than none. */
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
    term_printf(t, "\033_Gi=31,s=1,v=1,a=q,t=s,f=24;%s\033\\\033_Gi=32,s=1,v=1,a=q,t=d,f=24;AAAA\033\\", b64);
    term_printf(t, "\033_Ga=t,i=33,s=1,v=1,f=24,q=1;AAAA\033\\\033_Ga=f,i=33,r=1,x=0,y=0,s=1,v=1,f=24;AAAA\033\\"
                   "\033_Ga=d,d=I,i=33,q=2\033\\\033[?u\033[?1016$p\033[c");
    term_flush(t);

    char r[512];
    size_t n = 0;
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
    r[n] = 0;
    shm_unlink(name);            /* if the terminal read it, it's gone already */
    for (char *q = r; (q = strstr(q, "\033[?")); q += 3) {      /* "\033[?<flags>u": kitty keyboard */
        char *e = q + 3;
        while (*e >= '0' && *e <= '9') e++;
        if (*e == 'u') t->kbd = 1;
    }
    char *px = strstr(r, "\033[?1016;");                        /* 1 set, 2 not set, anything else: can't */
    t->mouse_px = px && (px[8] == '1' || px[8] == '2') && px[9] == '$';
    const char *edit = strstr(r, "i=33");
    if (!edit || strncmp(edit + strcspn(edit, ";\033"), ";OK", 3)) return GFX_NONE;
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
    /* own screen, no cursor, and no wrapping: text that hits the edge stops there instead of
     * scrolling everything up */
    term_printf(t, "\033[?1049h\033[?25l\033[?7l\033[2J");
    if (t->kbd) term_printf(t, "\033[>3u");     /* keys as escape codes, with press/repeat/release */
    term_printf(t, "\033[?1003h\033[?1006h");   /* the mouse, also when no button's down */
    if (t->mouse_px) term_printf(t, "\033[?1016h");
    term_printf(t, "\033]22;>crosshair\033\\");
    term_flush(t);
    return 0;
}

void term_close(struct term *t) {
    if (t->kbd) term_printf(t, "\033[<u");
    if (t->mouse_px) term_printf(t, "\033[?1016l");
    term_printf(t, "\033]22;<\033\\\033[?1006l\033[?1003l");
    term_printf(t, "\033[0m\033[?7h\033[?25h\033[?1049l");
    term_flush(t);
    tcsetattr(0, TCSAFLUSH, &saved);
    free(t->canvas);
    free(t->pack);
    free(t->out);
}

uint8_t *term_canvas(struct term *t, int w, int h) {
    size_t need = (size_t)w * h * 3;
    t->cw = w;
    t->ch = h;
    if (need > t->canvas_cap) {
        free(t->canvas);
        t->canvas = malloc(need);
        t->canvas_cap = t->canvas ? need : 0;
    }
    return t->canvas;
}

void term_present_cells(struct term *t) {
    const uint8_t *c = t->canvas;
    if (!c) return;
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

/* All but tiny ones go through shared memory: the terminal reads it and deletes it. Writing pixels
 * as text is what takes long, from a few KB on. In 2 MB pages: a zoom's picture is 6 MB, and
 * getting that 4 KB at a time took 3 ms. */
static uint8_t *shm_new(struct term *t, size_t n, char name[64]) {
    snprintf(name, 64, "/zc-%d-%u", (int)getpid(), ++t->shm_n);
    int fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
    if (fd < 0) return NULL;
    uint8_t *m = MAP_FAILED;
    if (!ftruncate(fd, (off_t)n)) m = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (m != MAP_FAILED) {
        madvise(m, n, MADV_HUGEPAGE);
        return m;
    }
    shm_unlink(name);
    return NULL;
}

static void shm_send(struct term *t, const char *head, uint8_t *m, size_t n, const char *name) {
    char b64[128];
    munmap(m, n);
    b64[base64((const uint8_t *)name, strlen(name), b64)] = 0;
    term_printf(t, "\033_G%s,t=s,S=%zu;%s\033\\", head, n, b64);
}

static int send_shm(struct term *t, const char *head, const uint8_t *px, size_t stride, size_t row, int h) {
    size_t n = row * h;
    char name[64];
    uint8_t *m = shm_new(t, n, name);
    if (!m) return -1;
    for (int y = 0; y < h; y++) memcpy(m + y * row, px + y * stride, row);
    shm_send(t, head, m, n, name);
    return 0;
}

uint8_t *term_image_mem(struct term *t, int w, int h) {
    if (t->gfx != GFX_SHM || w <= 0 || h <= 0) return NULL;
    t->mem.n = (size_t)w * h * 3;
    t->mem.w = w, t->mem.h = h;
    t->mem.m = shm_new(t, t->mem.n, t->mem.name);
    if (!t->mem.m) t->gfx = GFX_DIRECT;        /* stopped working: like send's */
    return t->mem.m;
}

void term_image_send(struct term *t, unsigned id) {
    if (!t->mem.m) return;
    char head[128];
    snprintf(head, sizeof head, "a=t,i=%u,s=%d,v=%d,f=24,q=2", id, t->mem.w, t->mem.h);
    shm_send(t, head, t->mem.m, t->mem.n, t->mem.name);
    t->mem.m = NULL;
}

static void send(struct term *t, const char *head, const uint8_t *px, size_t stride, size_t row, int h) {
    size_t n = row * h;
    if (t->gfx == GFX_SHM && n >= 1 << 12) {
        if (!send_shm(t, head, px, stride, row, h)) return;
        t->gfx = GFX_DIRECT;            /* shm stopped working: send the pixels instead */
    }
    if (n > t->pack_cap) {
        free(t->pack);
        t->pack = malloc(n);
        t->pack_cap = t->pack ? n : 0;
        if (!t->pack) return;
    }
    for (int r = 0; r < h; r++) memcpy(t->pack + r * row, px + r * stride, row);
    char chunk[4100];                   /* base64 in chunks of 4096 */
    for (size_t off = 0; off < n;) {
        size_t raw = n - off > 3072 ? 3072 : n - off;
        size_t len = base64(t->pack + off, raw, chunk);
        int first = off == 0;
        off += raw;
        if (first) term_printf(t, "\033_G%s,m=%d;", head, off < n);
        else term_printf(t, "\033_Gm=%d;", off < n);
        put(t, chunk, len);
        put(t, "\033\\", 2);
    }
}

void term_image(struct term *t, unsigned id, const uint8_t *rgb, size_t stride, int w, int h, int edit, int x, int y) {
    if (w <= 0 || h <= 0) return;
    char head[128];
    if (edit) snprintf(head, sizeof head, "a=f,i=%u,r=1,x=%d,y=%d,s=%d,v=%d,f=24,q=2", id, x, y, w, h);
    else snprintf(head, sizeof head, "a=t,i=%u,s=%d,v=%d,f=24,q=2", id, w, h);
    send(t, head, rgb, stride, (size_t)w * 3, h);
}

void term_image_rgba(struct term *t, unsigned id, const uint8_t *rgba, int w, int h) {
    if (w <= 0 || h <= 0) return;
    char head[128];
    snprintf(head, sizeof head, "a=t,i=%u,s=%d,v=%d,f=32,q=2", id, w, h);
    send(t, head, rgba, (size_t)w * 4, (size_t)w * 4, h);
}

void term_place(struct term *t, unsigned id, unsigned pid, int col, int row, int X, int Y, int sx, int sy, int sw,
                int sh, int z) {
    if (sw <= 0 || sh <= 0) {           /* 0 would mean "all of it" */
        term_unplace(t, id, pid);
        return;
    }
    term_printf(t, "\033[%d;%dH\033_Ga=p,i=%u,p=%u,x=%d,y=%d,w=%d,h=%d,X=%d,Y=%d,z=%d,C=1,q=2\033\\", row, col, id, pid,
                sx, sy, sw, sh, X, Y, z);
}

void term_stretch(struct term *t, unsigned id, unsigned pid, int col, int row, int cols, int rows, int sx, int sy,
                  int sw, int sh, int z) {
    term_printf(t, "\033[%d;%dH\033_Ga=p,i=%u,p=%u,x=%d,y=%d,w=%d,h=%d,c=%d,r=%d,z=%d,C=1,q=2\033\\", row, col, id, pid,
                sx, sy, sw, sh, cols, rows, z);
}

void term_unplace(struct term *t, unsigned id, unsigned pid) { term_printf(t, "\033_Ga=d,d=i,i=%u,p=%u,q=2\033\\", id, pid); }

void term_forget(struct term *t, unsigned id) { term_printf(t, "\033_Ga=d,d=I,i=%u,q=2\033\\", id); }
