#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "heat.h"
#include "term.h"

#define VERSION "0.0.2"
#define MS 1000000LL

static volatile sig_atomic_t resized = 1, quit;
static void on_winch(int s) { resized = 1; }
static void on_quit(int s) { quit = 1; }

static int64_t now(clockid_t c) {
    struct timespec t;
    clock_gettime(c, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* ---- a tiny pixel font, for the axis: small, and it sits exactly on its price */

#define GW 5
#define GH 9
static const char *const GLYPHS = "0123456789.-:";
static const char *const FONT[13][GH] = {
    { ".###.", "#...#", "#...#", "#..##", "#.#.#", "##..#", "#...#", "#...#", ".###." },
    { "..#..", ".##..", "#.#..", "..#..", "..#..", "..#..", "..#..", "..#..", "#####" },
    { ".###.", "#...#", "....#", "....#", "...#.", "..#..", ".#...", "#....", "#####" },
    { ".###.", "#...#", "....#", "....#", "..##.", "....#", "....#", "#...#", ".###." },
    { "...#.", "..##.", ".#.#.", "#..#.", "#..#.", "#####", "...#.", "...#.", "...#." },
    { "#####", "#....", "#....", "####.", "....#", "....#", "....#", "#...#", ".###." },
    { ".###.", "#...#", "#....", "#....", "####.", "#...#", "#...#", "#...#", ".###." },
    { "#####", "....#", "....#", "...#.", "...#.", "..#..", "..#..", ".#...", ".#..." },
    { ".###.", "#...#", "#...#", "#...#", ".###.", "#...#", "#...#", "#...#", ".###." },
    { ".###.", "#...#", "#...#", "#...#", ".####", "....#", "....#", "#...#", ".###." },
    { ".....", ".....", ".....", ".....", ".....", ".....", ".....", "##...", "##..." },
    { ".....", ".....", ".....", ".....", ".###.", ".....", ".....", ".....", "....." },
    { ".....", ".....", "..#..", "..#..", ".....", ".....", "..#..", "..#..", "....." },
};

static int text_width(const char *s, int scale) {
    int w = 0;
    for (; *s; s++) w += (*s == '.' ? 3 : GW + 1) * scale;
    return w;
}

static void text(uint8_t *px, int cw, int ch, int x, int y, const char *s, const uint8_t *c, int scale) {
    for (; *s; s++) {
        const char *g = strchr(GLYPHS, *s);
        if (!g) { x += (GW + 1) * scale; continue; }
        const char *const *rows = FONT[g - GLYPHS];
        for (int r = 0; r < GH * scale; r++)
            for (int q = 0; q < GW * scale; q++) {
                int X = x + q, Y = y + r;
                if (rows[r / scale][q / scale] != '#' || X < 0 || Y < 0 || X >= cw || Y >= ch) continue;
                memcpy(px + ((size_t)Y * cw + X) * 3, c, 3);
            }
        x += (*s == '.' ? 3 : GW + 1) * scale;
    }
}

static void rect(uint8_t *px, int cw, int ch, int x, int y, int w, int h, const uint8_t *c) {
    for (int Y = y < 0 ? 0 : y; Y < y + h && Y < ch; Y++)
        for (int X = x < 0 ? 0 : x; X < x + w && X < cw; X++) memcpy(px + ((size_t)Y * cw + X) * 3, c, 3);
}

/* 1, 2, 2.5, 5 times a power of ten: the first that leaves `gap` pixels between labels. */
static double nice_step(double dp, double gap, double tick) {
    for (double p = tick; p < 1e12; p *= 10) {
        static const double m[] = { 1, 2, 2.5, 5 };
        for (int i = 0; i < 4; i++)
            if (p * m[i] / dp >= gap) return p * m[i];
    }
    return 1;
}

static int decimals(double step, int max) {
    int d = 0;
    while (d < max && fabs(step * pow(10, d) - round(step * pow(10, d))) > 1e-6) d++;
    return d;
}

/* ---- painting */

static void blend(uint8_t *px, int cw, int ch, int x, int y, const uint8_t *c, float a) {
    if (x < 0 || y < 0 || x >= cw || y >= ch) return;
    uint8_t *p = px + ((size_t)y * cw + x) * 3;
    for (int i = 0; i < 3; i++) p[i] = (uint8_t)(p[i] + (c[i] - p[i]) * a);
}

static const uint8_t AXIS_BG[3] = { 13, 15, 20 }, AXIS_FG[3] = { 120, 128, 140 }, MID_BG[3] = { 205, 212, 218 },
                     MID_FG[3] = { 13, 15, 20 }, BUY[3] = { 120, 255, 170 }, SELL[3] = { 255, 105, 105 },
                     LINE[2][3] = { { 60, 220, 120 }, { 240, 80, 80 } };

/* The coloured heatmap is ready-made, so this is mostly copying: two pieces a row, since its
 * columns are a ring. Then lines and trades on top. */
static void paint(uint8_t *px, int cw, const struct heat *h) {
    int w = h->w, rows = h->h;
    size_t s0 = (size_t)((h->k + 1) % w), right = (size_t)w - s0;
    for (int y = 0; y < rows; y++) {
        uint8_t *dst = px + (size_t)y * cw * 3;
        const uint8_t *src = h->pix + (size_t)(h->view + y) * w * 3;
        memcpy(dst, src + s0 * 3, right * 3);
        memcpy(dst + right * 3, src, s0 * 3);
        for (int x = w; x < cw; x++) memcpy(dst + (size_t)x * 3, AXIS_BG, 3);
    }
    for (int s = 0; s < 2; s++)
        for (int x = 0, prev = -1; x < w; x++) {
            int64_t k = h->k - (w - 1) + x, slot = k % w;
            int r = k >= 0 && h->slot_k[slot] == k && h->best_row[s][slot] >= 0 ? h->best_row[s][slot] - h->view : -1;
            if (r < 0 || r >= rows) { prev = -1; continue; }
            int a = prev < 0 ? r : prev < r ? prev : r, b = prev < 0 ? r : prev > r ? prev : r;
            for (int y = a; y <= b; y++) blend(px, cw, rows, x, y, LINE[s], 1);
            prev = r;
        }
}

static void paint_dots(uint8_t *px, int cw, const struct heat *h, float dot) {
    int w = h->w, rows = h->h;
    int64_t first = h->k - (w - 1);
    size_t lo = 0, hi = h->ndots;           /* dots are in column order: skip what scrolled off */
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (h->dots[m].col < first - 8) lo = m + 1;
        else hi = m;
    }
    /* a pie: green for the share bought aggressively, red for sold, clockwise from the top.
     * Which side of the split a pixel is on is a cross product, no angles. */
    for (size_t i = lo; i < h->ndots; i++) {
        const struct dot *d = &h->dots[i];
        float total = d->buy + d->sell, x = (float)(d->col - first), y = (float)((h->top - d->price) / h->dp - h->view);
        float r = dot * cbrtf(total / d->scale) * .5f;
        r = r < dot * .6f ? dot * .6f : r > dot * 4 ? dot * 4 : r;
        if (x - r >= w || y + r < 0 || y - r >= rows) continue;
        float bought = d->buy / total, a = bought * 6.2831853f, sx = sinf(a), sy = -cosf(a);
        float in2 = (r - .5f) * (r - .5f), out2 = (r + .5f) * (r + .5f);
        float ring2 = r >= 2.5f ? (r - 1) * (r - 1) : out2;         /* a 1 px dark rim, if there's room */
        int R = (int)ceilf(r + 1), X = (int)x, Y = (int)y;
        for (int dy = -R; dy <= R; dy++)
            for (int dx = -R; dx <= R; dx++) {
                float d2 = (float)(dx * dx + dy * dy);
                if (d2 >= out2 || X + dx >= w) continue;
                int buy;
                if (bought >= 1) buy = 1;
                else if (bought <= 0) buy = 0;
                else {
                    int right = dx > 0 || (dx == 0 && dy < 0);         /* clockwise from the top by < 180° */
                    float cr = dx * sy - dy * sx;                      /* > 0: before the split */
                    buy = a <= 3.14159265f ? right && cr > 0 : right || cr > 0;
                }
                const uint8_t *c = buy ? BUY : SELL;
                uint8_t edge[3] = { (uint8_t)(c[0] / 3), (uint8_t)(c[1] / 3), (uint8_t)(c[2] / 3) };
                float cover = d2 <= in2 ? 1 : r + .5f - sqrtf(d2);   /* soft only on the rim */
                blend(px, cw, rows, X + dx, Y + dy, d2 > ring2 ? edge : c, cover * .9f);
            }
    }
}

/* Labels on round prices, and the mid in a box, exactly where they are. */
static void axis(uint8_t *px, int cw, const struct heat *h, double mid, int precision, int scale) {
    int rows = h->h, gh = GH * scale;
    double top = h->top - h->view * h->dp, step = nice_step(h->dp, gh * 3.5, h->book.tick);
    int d = decimals(step, precision);
    char s[32];
    for (double p = floor(top / step) * step; (top - p) / h->dp < rows; p -= step) {
        int y = (int)((top - p) / h->dp);
        if (y < 0 || (!isnan(mid) && fabs(y - (top - mid) / h->dp) < gh * 1.5)) continue;   /* under the mid's box */
        rect(px, cw, rows, h->w, y, 4 * scale, scale, AXIS_FG);
        snprintf(s, sizeof s, "%.*f", d, p);
        text(px, cw, rows, h->w + 7 * scale, y - gh / 2, s, AXIS_FG, scale);
    }
    if (isnan(mid)) return;
    int y = (int)((top - mid) / h->dp);
    if (y < 0 || y >= rows) return;
    snprintf(s, sizeof s, "%.*f", precision, mid);
    rect(px, cw, rows, h->w, y - gh / 2 - 2 * scale, cw - h->w, gh + 4 * scale, MID_BG);
    text(px, cw, rows, h->w + 7 * scale, y - gh / 2, s, MID_FG, scale);
}

/* ---- latency, for the status bar */

#define BUCKETS 100000
struct hist { uint64_t n[BUCKETS + 1], total; };
static void hist_add(struct hist *h, int64_t ns) {
    int64_t i = ns < 0 ? 0 : ns / 100;          /* 0.1 µs buckets up to 10 ms */
    h->n[i > BUCKETS ? BUCKETS : i]++;
    h->total++;
}
static double hist_p50(const struct hist *h) {
    uint64_t want = (h->total + 1) / 2, seen = 0;
    for (int i = 0; i <= BUCKETS; i++)
        if ((seen += h->n[i]) >= want && want) return i * 100 + 50;
    return 0;
}
static const char *fmt_ns(double ns, char *b) {
    if (ns < 1e6) snprintf(b, 16, "%.0f µs", ns / 1e3);
    else snprintf(b, 16, "%.1f ms", ns / 1e6);
    return b;
}

/* ---- state */

static struct {
    struct term t;
    struct heat h;
    struct tape tape;
    int ready, follow, dirty, rebuild, target, axis_cols, scale;
    double tick;
    int64_t dt;                 /* -d */
    int precision;
    char name[64], status[128];
    int64_t ref_at, drawn_at;

    /* live */
    const char *host, *port, *symbol;
    int fd, synced;
    char *buf;
    size_t len, cap;
    uint64_t seq;
    int64_t retry_at, pending_recv, pending_exch, last_ts, last_arrival;
    struct hist draw_h, screen_h, exch_h;

    /* replay */
    struct zq_data file;
    int replay, paused;
    double speed;
    int64_t vnow, wall;
    size_t upto;
} z;

static double json_num(const char *j, size_t n, const char *key) {
    const char *p = memmem(j, n, key, strlen(key));
    return p ? strtod(p + strlen(key), NULL) : NAN;
}

static void set_symbol(const char *json, size_t n) {
    if (z.ready) return;
    z.tick = json_num(json, n, "\"minTick\":");
    double prec = json_num(json, n, "\"precision\":");
    z.precision = isnan(prec) ? 2 : (int)prec;
    const char *s = memmem(json, n, "\"symbol\":\"", 10), *x = memmem(json, n, "\"exchange\":\"", 12);
    int sl = s ? (int)strcspn(s + 10, "\"") : 0, xl = x ? (int)strcspn(x + 12, "\"") : 0;
    snprintf(z.name, sizeof z.name, "%.*s%s%.*s", xl, x ? x + 12 : "", xl ? ":" : "", sl, s ? s + 10 : "?");
    heat_init(&z.h, isnan(z.tick) ? 0.01 : z.tick);
    if (z.dt > 0) z.h.dt = z.dt;
    z.ready = 1;
    resized = 1;
}

/* Price per row stays a power of two times the tick, so every row covers the same number
 * of ticks and the heatmap doesn't stripe. */
static void fit_price(double price, int rows) {
    double dp = z.h.book.tick;
    while (rows * dp * 2 < price * 0.002) dp *= 2;
    z.h.dp = dp;
}

static void center(double price) {
    heat_center(&z.h, price);
    z.target = z.h.view;
    z.rebuild = 1;
}

static double view_mid(void) { return z.h.top - (z.h.view + z.h.h / 2.0) * z.h.dp; }

/* ---- live */

static int dial(void) {
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *res;
    if (getaddrinfo(z.host, z.port, &hints, &res)) return -1;
    int fd = -1;
    for (struct addrinfo *ai = res; ai && fd < 0; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd >= 0 && connect(fd, ai->ai_addr, ai->ai_addrlen)) { close(fd); fd = -1; }
    }
    freeaddrinfo(res);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    char sub[160];
    int n = snprintf(sub, sizeof sub, "{\"op\": \"sub\", \"symbols\": [\"%s\"]}\n", z.symbol);
    if (write(fd, sub, n) != n) { close(fd); return -1; }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    return fd;
}

static void lost(const char *why) {
    if (z.fd >= 0) close(z.fd);
    z.fd = -1;
    z.len = 0;
    z.synced = 0;
    z.retry_at = now(CLOCK_MONOTONIC) + 1000 * MS;
    snprintf(z.status, sizeof z.status, "%s, reconnecting", why);
    z.dirty = 1;
}

static void frame(const struct zq_frame *f, const char *p) {
    if (f->type == ZQ_SYMBOL) set_symbol(p, f->count);
    if (f->type == ZQ_ERROR) snprintf(z.status, sizeof z.status, "relay: %.*s", (int)(f->count > 100 ? 100 : f->count), p);
    if (f->type != ZQ_EVENTS || !f->count) return;
    const struct zq_event *e = (const struct zq_event *)p;
    if (!z.synced) {
        if (zq_action(e) != ZQ_R) return;
        z.synced = 1;
        z.status[0] = 0;
    } else if (f->seq != z.seq + 1) {
        lost("missed a frame");
        return;
    }
    z.seq = f->seq;
    tape_add(&z.tape, e, f->count);
    for (uint32_t i = 0; i < f->count; i++)
        if (e[i].ts > z.last_ts) z.last_ts = e[i].ts;
    z.last_arrival = now(CLOCK_REALTIME);
    if (!z.pending_recv && !(zq_flags(e) & ZQ_SNAPSHOT)) {     /* the oldest frame not on screen yet */
        z.pending_recv = f->ts_recv;
        z.pending_exch = e[f->count - 1].ts;
    }
    z.dirty = 1;
}

static void live_read(void) {
    for (;;) {
        if (z.cap - z.len < 1 << 16) {
            z.cap = z.cap ? z.cap * 2 : 1 << 20;
            z.buf = realloc(z.buf, z.cap);
        }
        ssize_t r = recv(z.fd, z.buf + z.len, z.cap - z.len, 0);
        if (r > 0) { z.len += (size_t)r; continue; }
        if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) { lost("relay gone"); return; }
        break;
    }
    size_t off = 0;
    while (z.len - off >= 32) {
        struct zq_frame f;
        memcpy(&f, z.buf + off, 32);
        size_t need = 32 + zq_payload(&f);
        if (f.version != ZQ_VERSION) { lost("bad frame"); return; }
        if (z.len - off < need) break;
        frame(&f, z.buf + off + 32);
        if (z.fd < 0) return;
        off += need;
    }
    memmove(z.buf, z.buf + off, z.len - off);
    z.len -= off;
}

/* ---- drawing */

static void layout(void) {
    term_size(&z.t);
    z.scale = z.t.cell_h >= 34 ? 2 : 1;
    char probe[64];
    double mid = heat_mid(&z.h);
    int digits = snprintf(probe, sizeof probe, "%.*f", z.precision, isnan(mid) ? 100000.0 : mid);
    if (z.t.gfx) {
        int px = text_width(probe, z.scale) + 12 * z.scale;
        z.axis_cols = (px + z.t.cell_w - 1) / z.t.cell_w;
    } else {
        z.axis_cols = digits + 2;
    }
    int cols = z.t.cols - z.axis_cols, rows = z.t.rows - 1;
    if (cols < 4) cols = 4;
    if (rows < 2) rows = 2;
    heat_resize(&z.h, z.t.gfx ? cols * z.t.cell_w : cols, z.t.gfx ? rows * z.t.cell_h : rows * 2);
    center(!isnan(mid) ? mid : 0);
    if (isnan(mid)) z.h.top = 0;
}

static void status(struct term *t) {
    char a[16], b[16], c[16];
    const char *bg = "\033[48;2;17;20;27m", *dim = "\033[38;2;140;148;160m", *sep = "\033[38;2;60;66;78m \xe2\x94\x82 ";
    term_printf(t, "\033[%d;1H%s\033[K %s\033[1;38;2;225;230;235m%s\033[22m%s", t->rows, bg, dim, z.name, sep);
    if (z.replay)
        term_printf(t, "%sreplay %gx%s", dim, z.speed, z.paused ? (z.upto == z.tape.n ? ", end" : ", paused") : "");
    else
        term_printf(t, "%slive%s%sexchange to screen %s%srelay to screen %s", dim, sep, dim,
                    fmt_ns(hist_p50(&z.exch_h) * 1000, a), sep, fmt_ns(hist_p50(&z.screen_h), b));
    term_printf(t, "%s%s%g ms a column%s%sdraw %s", sep, dim, z.h.dt / 1e6, sep, dim, fmt_ns(hist_p50(&z.draw_h), c));
    term_printf(t, "%s\033[38;2;95;102;115m%s\033[0m", sep,
                z.status[0] ? z.status : "q  +- time  [] price  \xe2\x86\x91\xe2\x86\x93 pan  f follow  space ,.");
}

static void draw(void) {
    int64_t t0 = now(CLOCK_MONOTONIC);
    struct term *t = &z.t;
    int cw = t->gfx ? t->cols * t->cell_w : z.h.w;
    uint8_t *px = term_canvas(t, cw, z.h.h);
    if (!px) return;
    double mid = heat_mid(&z.h);
    paint(px, cw, &z.h);
    paint_dots(px, cw, &z.h, t->gfx ? t->cell_h / 5.f : .7f);
    if (t->gfx && z.h.top) axis(px, cw, &z.h, mid, z.precision, z.scale);
    term_printf(t, "\033[?2026h");          /* the terminal shows it all at once */
    term_present(t);

    if (!t->gfx && z.h.top) {               /* half blocks: the axis is text */
        double top = z.h.top - z.h.view * z.h.dp, step = nice_step(z.h.dp, 6, z.h.book.tick);
        int img = t->cols - z.axis_cols, d = decimals(step, z.precision), mid_row = (int)((top - mid) / z.h.dp / 2);
        for (int r = 0; r < t->rows - 1; r++) term_printf(t, "\033[%d;%dH\033[0m\033[K", r + 1, img + 1);
        for (double p = floor(top / step) * step; (top - p) / z.h.dp < z.h.h; p -= step)
            term_printf(t, "\033[%d;%dH\033[38;2;120;128;140m %.*f", (int)((top - p) / z.h.dp / 2) + 1, img + 1, d, p);
        if (!isnan(mid) && mid_row >= 0 && mid_row < t->rows - 1)
            term_printf(t, "\033[%d;%dH\033[1;38;2;13;15;20;48;2;205;212;218m %.*f \033[0m", mid_row + 1, img + 1,
                        z.precision, mid);
    }
    status(t);
    term_printf(t, "\033[?2026l");
    term_flush(t);

    int64_t t1 = now(CLOCK_MONOTONIC);
    hist_add(&z.draw_h, t1 - t0);
    if (z.pending_recv) {
        int64_t wall = now(CLOCK_REALTIME);
        hist_add(&z.screen_h, wall - z.pending_recv);
        hist_add(&z.exch_h, (wall - z.pending_exch) / 1000);     /* kept in µs: it's ~100 ms */
        z.pending_recv = 0;
    }
    z.drawn_at = t1;
    z.dirty = 0;
    term_prepare(t);                        /* the next canvas, while nothing waits on it */
}

/* ---- keys */

static void key(const char *k, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char c = k[i];
        if (c == 'q' || c == 3) quit = 1;
        else if (c == '+' || c == '=') { if (z.h.dt > MS) z.h.dt /= 2; z.rebuild = 1; }
        else if (c == '-') { if (z.h.dt < 3600000 * MS) z.h.dt *= 2; z.rebuild = 1; }
        else if (c == ']' || c == '[') {         /* zoom the price around the middle of the screen */
            double mid = view_mid();
            z.h.dp = c == ']' ? z.h.dp / 2 : z.h.dp * 2;
            center(mid);
        } else if (c == 'f') {
            z.follow = !z.follow;
        } else if (c == ' ' && z.replay) z.paused = !z.paused;
        else if (c == '.' && z.replay) z.speed *= 2;
        else if (c == ',' && z.replay) z.speed /= 2;
        else if (c == '\033' && i + 2 < n && k[i + 1] == '[' && (k[i + 2] == 'A' || k[i + 2] == 'B')) {
            z.target += (k[i + 2] == 'A' ? -1 : 1) * z.h.h / 4;
            z.follow = 0;
            i += 2;
        }
        z.dirty = 1;
    }
}

/* Where the screen should be: follow the price with some slack, slide there smoothly, and only
 * redraw from scratch when it runs off what's kept. */
static void scroll(void) {
    double mid = heat_mid(&z.h);
    if (z.follow && !isnan(mid)) {
        double row = (z.h.top - mid) / z.h.dp - z.h.view;
        if (row < z.h.h * .3 || row > z.h.h * .7) z.target = (int)((z.h.top - mid) / z.h.dp - z.h.h / 2.0);
    }
    if (z.target < 0 || z.target > z.h.hb - z.h.h) {
        center(z.h.top - (z.target + z.h.h / 2.0) * z.h.dp);
        return;
    }
    int d = z.target - z.h.view;
    if (!d) return;
    z.h.view += d / 6 ? d / 6 : d > 0 ? 1 : -1;
    z.dirty = 1;
}

/* ---- one frame to a file, no terminal: for tests and benchmarks */

static int ppm(const char *out, int w, int h, double at) {
    int64_t end = z.tape.n ? z.tape.ev[0].ts + (int64_t)(at * 1e9) : 0;
    size_t upto = 0;
    while (upto < z.tape.n && (at <= 0 || z.tape.ev[upto].ts <= end)) upto++;
    heat_resize(&z.h, w, h);
    heat_advance(&z.h, &z.tape, upto);
    double mid = heat_mid(&z.h);
    if (isnan(mid)) { fprintf(stderr, "zc: no book at that point\n"); return 1; }
    double lo = mid, hi = mid;              /* frame where it traded, with some room */
    for (size_t i = 0; i < z.h.ndots; i++)
        if (z.h.dots[i].col > z.h.k - w) {
            if (z.h.dots[i].price < lo) lo = z.h.dots[i].price;
            if (z.h.dots[i].price > hi) hi = z.h.dots[i].price;
        }
    z.h.dp = z.h.book.tick;
    while ((hi - lo) * 1.4 > h * z.h.dp) z.h.dp *= 2;
    heat_center(&z.h, (lo + hi) / 2);
    int64_t t0 = now(CLOCK_MONOTONIC);
    heat_rebuild(&z.h, &z.tape, upto);
    int64_t t1 = now(CLOCK_MONOTONIC);
    heat_set_ref(&z.h, heat_sample_ref(&z.h));
    int cw = w + text_width("100000.00", 1) + 14;
    uint8_t *px = malloc((size_t)cw * h * 3);
    int64_t t2 = now(CLOCK_MONOTONIC), part[3] = { 0 };
    for (int i = 0; i < 100; i++) {
        int64_t a = now(CLOCK_MONOTONIC);
        paint(px, cw, &z.h);
        int64_t b = now(CLOCK_MONOTONIC);
        paint_dots(px, cw, &z.h, h / 180.f);
        int64_t c = now(CLOCK_MONOTONIC);
        axis(px, cw, &z.h, heat_mid(&z.h), z.precision, 1);
        part[0] += b - a, part[1] += c - b, part[2] += now(CLOCK_MONOTONIC) - c;
    }
    int64_t t3 = now(CLOCK_MONOTONIC);
    printf("zc: heatmap + lines %.3f ms, trades %.3f ms, axis %.3f ms\n", part[0] / 1e8, part[1] / 1e8, part[2] / 1e8);
    FILE *f = fopen(out, "wb");
    if (!f) return 1;
    fprintf(f, "P6\n%d %d\n255\n", cw, h);
    fwrite(px, 3, (size_t)cw * h, f);
    fclose(f);
    printf("zc: %zu events, rebuild %.2f ms, frame %.3f ms (%dx%d)\n", upto, (double)(t1 - t0) / 1e6,
           (double)(t3 - t2) / 100 / 1e6, cw, h);
    free(px);
    return 0;
}

static void usage(FILE *f) {
    fprintf(f, "usage: zc [-h host] [-p port] [symbol]   live from zqd (default binance:BTCUSDT on 127.0.0.1)\n"
               "       zc file.zq                        replay a recording\n"
               "       zc -P out.ppm [-g WxH] [-a secs] [-d ms] file.zq   one frame to a file\n"
               "  -d ms   time per column (default 100)\n"
               "keys:  q quit, + - time zoom, [ ] price zoom, up/down pan, f follow the price,\n"
               "       space pause, , . slower/faster (replay)\n");
}

int main(int argc, char **argv) {
    const char *out = NULL;
    int w = 1600, h = 900, opt;
    double at = 0;
    z.host = "127.0.0.1";
    z.port = ZQ_PORT;
    z.fd = -1;
    while ((opt = getopt(argc, argv, "h:p:P:g:a:d:v")) != -1) {
        switch (opt) {
        case 'h': z.host = optarg; break;
        case 'p': z.port = optarg; break;
        case 'P': out = optarg; break;
        case 'g': sscanf(optarg, "%dx%d", &w, &h); break;
        case 'a': at = atof(optarg); break;
        case 'd': z.dt = (int64_t)(atof(optarg) * MS); break;
        case 'v': puts("zc " VERSION); return 0;
        default: usage(stderr); return 2;
        }
    }
    const char *arg = optind < argc ? argv[optind] : NULL;
    z.follow = 1;
    z.speed = 1;

    if (arg && strstr(arg, ".zq")) {
        if (zq_load(&z.file, arg)) { fprintf(stderr, "zc: can't read %s\n", arg); return 1; }
        set_symbol(z.file.json, z.file.json_len);
        z.tape.ev = z.file.events;
        z.tape.n = z.file.count;
        z.replay = 1;
        if (out) return ppm(out, w, h, at);
    } else {
        z.symbol = arg ? arg : "binance:BTCUSDT";
        if ((z.fd = dial()) < 0) {
            fprintf(stderr, "zc: can't reach zqd on %s port %s (is it running?)\n", z.host, z.port);
            return 1;
        }
    }

    if (term_open(&z.t)) { fprintf(stderr, "zc: needs a terminal\n"); return 1; }
    struct sigaction sa = { .sa_handler = on_winch };
    sigaction(SIGWINCH, &sa, NULL);
    sa.sa_handler = on_quit;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    snprintf(z.status, sizeof z.status, z.replay ? "" : "waiting for the book");
    z.wall = now(CLOCK_MONOTONIC);
    if (z.replay && z.tape.n) z.vnow = z.tape.ev[0].ts;

    while (!quit) {
        int64_t t = now(CLOCK_MONOTONIC);
        int moving = z.dirty || z.h.view != z.target || (z.replay && !z.paused) || (!z.replay && z.synced);
        int wait = moving ? (int)((z.drawn_at + 4 * MS - t) / MS) : 250;
        struct pollfd p[2] = { { 0, POLLIN, 0 }, { z.fd, POLLIN, 0 } };
        poll(p, z.fd >= 0 ? 2 : 1, wait < 0 ? 0 : wait > 250 ? 250 : wait);
        if (p[0].revents & POLLIN) {
            char k[64];
            ssize_t n = read(0, k, sizeof k);
            if (n > 0) key(k, (size_t)n);
        }
        if (z.fd >= 0 && p[1].revents) live_read();
        t = now(CLOCK_MONOTONIC);
        if (!z.replay && z.fd < 0 && t >= z.retry_at && (z.fd = dial()) < 0) z.retry_at = t + 1000 * MS;
        if (!z.ready) continue;
        if (resized) { resized = 0; layout(); z.dirty = 1; }

        /* the clock: replay's own, or live's newest event plus however long ago it came */
        int64_t clock;
        if (z.replay) {
            if (!z.paused) z.vnow += (int64_t)((t - z.wall) * z.speed);
            z.wall = t;
            while (z.upto < z.tape.n && z.tape.ev[z.upto].ts <= z.vnow) z.upto++;
            if (z.upto == z.tape.n) z.paused = 1;
            clock = z.vnow;
        } else {
            z.upto = z.tape.n;
            int64_t since = now(CLOCK_REALTIME) - z.last_arrival;
            clock = z.last_ts ? z.last_ts + (since < 5000 * MS ? since : 5000 * MS) : 0;
        }

        if (z.upto > z.h.cursor && !z.rebuild) heat_advance(&z.h, &z.tape, z.upto), z.dirty = 1;
        if (!z.rebuild && z.h.top && clock && heat_tick(&z.h, clock)) z.dirty = 1;
        double mid = heat_mid(&z.h);
        if (!isnan(mid) && !z.h.top) { fit_price(mid, z.h.h); layout(); }
        if (z.h.top && !z.rebuild) scroll();
        if (z.rebuild) {
            heat_rebuild(&z.h, &z.tape, z.upto);
            if (clock) heat_tick(&z.h, clock);
            z.rebuild = 0;
            z.dirty = 1;
            z.ref_at = 0;
        }
        if (t - z.ref_at > 1000 * MS) {          /* colour scale: checked every second, changed rarely */
            z.ref_at = t;
            if (heat_set_ref(&z.h, heat_sample_ref(&z.h))) z.dirty = 1;
        }
        if (z.dirty && now(CLOCK_MONOTONIC) - z.drawn_at >= 4 * MS) draw();
    }
    term_close(&z.t);
    heat_free(&z.h);
    return 0;
}
