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

#define VERSION "0.0.1"
#define MS 1000000LL

static volatile sig_atomic_t resized = 1, quit;
static void on_winch(int s) { resized = 1; }
static void on_quit(int s) { quit = 1; }

static int64_t now(clockid_t c) {
    struct timespec t;
    clock_gettime(c, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* ---- colour */

static uint8_t lut[256][3];

/* black, deep blue, blue, cyan, yellow, white: quiet to busy */
static void make_lut(void) {
    static const float stop[][4] = { { 0, 0, 0, 0 },          { .15f, 8, 16, 60 },    { .35f, 10, 70, 150 },
                                     { .55f, 0, 170, 190 },   { .78f, 235, 210, 60 }, { 1, 255, 255, 240 } };
    for (int i = 0, s = 0; i < 256; i++) {
        float x = i / 255.f;
        while (x > stop[s + 1][0]) s++;
        float f = (x - stop[s][0]) / (stop[s + 1][0] - stop[s][0]);
        for (int c = 0; c < 3; c++) lut[i][c] = (uint8_t)(stop[s][c + 1] + f * (stop[s + 1][c + 1] - stop[s][c + 1]));
    }
}

/* What counts as "a lot" right now: a high percentile of what's on screen. */
static int cmp_float(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }
static float reference(const struct heat *h) {
    static float sample[8192];
    size_t total = (size_t)h->w * h->h, step = total / 8192 + 1, n = 0;
    for (size_t i = 0; i < total && n < 8192; i += step)
        if (h->cell[i] > 0) sample[n++] = h->cell[i];
    if (!n) return 1;
    qsort(sample, n, sizeof *sample, cmp_float);
    return sample[n * 995 / 1000];
}

static void pixel(uint8_t *px, int w, int h, int x, int y, const uint8_t *c, float a) {
    if (x < 0 || y < 0 || x >= w || y >= h) return;
    uint8_t *p = px + ((size_t)y * w + x) * 3;
    for (int i = 0; i < 3; i++) p[i] = (uint8_t)(p[i] + (c[i] - p[i]) * a);
}

/* The heatmap, the best bid and ask, and trades as dots. */
static void paint(uint8_t *px, const struct heat *h, float ref, float dot) {
    int w = h->w, hh = h->h;
    float inv = 1 / ref;
    for (int x = 0; x < w; x++) {
        int64_t k = h->k - (w - 1) + x, slot = k % w;
        const float *col = k >= 0 && h->slot_k[slot] == k ? h->cell + slot * hh : NULL;
        for (int y = 0; y < hh; y++) {
            uint8_t *p = px + ((size_t)y * w + x) * 3;
            float v = col ? col[y] * inv : 0;
            const uint8_t *c = lut[v <= 0 ? 0 : v >= 1 ? 255 : (int)(sqrtf(v) * 255)];
            p[0] = c[0], p[1] = c[1], p[2] = c[2];
        }
    }
    static const uint8_t line[2][3] = { { 60, 220, 120 }, { 240, 80, 80 } };
    for (int s = 0; s < 2; s++)
        for (int x = 0, prev = -1; x < w; x++) {
            int64_t k = h->k - (w - 1) + x, slot = k % w;
            int r = k >= 0 && h->slot_k[slot] == k ? h->best_row[s][slot] : -1;
            if (r < 0) { prev = -1; continue; }
            int a = prev < 0 ? r : prev < r ? prev : r, b = prev < 0 ? r : prev > r ? prev : r;
            for (int y = a; y <= b; y++) pixel(px, w, hh, x, y, line[s], 1);
            prev = r;
        }
    static const uint8_t buy[3] = { 120, 255, 170 }, sell[3] = { 255, 110, 110 }, rim[3] = { 0, 0, 0 };
    for (size_t i = 0; i < h->ndots; i++) {
        const struct dot *d = &h->dots[i];
        int x = (int)(d->col - (h->k - (w - 1))), y = (int)((h->top - d->price) / h->dp);
        if (x < 0 || x >= w || y < -20 || y >= hh + 20) continue;
        float r = dot * cbrtf(d->size / (float)(h->trade_avg > 0 ? h->trade_avg : 1)) * .5f;
        if (r < dot * .6f) r = dot * .6f;
        if (r > dot * 4) r = dot * 4;
        int ri = (int)ceilf(r);
        for (int dy = -ri; dy <= ri; dy++)
            for (int dx = -ri; dx <= ri; dx++) {
                float dd = sqrtf((float)(dx * dx + dy * dy));
                if (dd > r) continue;
                pixel(px, w, hh, x + dx, y + dy, dd > r - 1 ? rim : d->side == ZQ_BID ? buy : sell, dd > r - 1 ? .5f : .8f);
            }
    }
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
    if (ns < 1e6) snprintf(b, 16, "%.1f µs", ns / 1e3);
    else snprintf(b, 16, "%.1f ms", ns / 1e6);
    return b;
}

/* ---- state */

static struct {
    struct term t;
    struct heat h;
    struct tape tape;
    int ready, follow, dirty, rebuild, axis_w;
    double tick;
    int64_t dt;                 /* -d */
    int precision;
    char name[64], status[128];
    float ref;
    int64_t ref_at, drawn_at;

    /* live */
    const char *host, *port, *symbol;
    int fd, synced;
    char *buf;
    size_t len, cap;
    uint64_t seq;
    int64_t retry_at, pending_recv, pending_exch;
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
    z.h.top = ceil(z.h.top / z.h.book.tick) * z.h.book.tick;
    z.rebuild = 1;
}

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
    char probe[64];
    double mid = heat_mid(&z.h);
    z.axis_w = snprintf(probe, sizeof probe, "%.*f", z.precision, isnan(mid) ? 100000.0 : mid) + 2;
    int cols = z.t.cols - z.axis_w, rows = z.t.rows - 1;
    if (cols < 4) cols = 4;
    if (rows < 2) rows = 2;
    int w = z.t.gfx ? cols * z.t.cell_w : cols, h = z.t.gfx ? rows * z.t.cell_h : rows * 2;
    heat_resize(&z.h, w, h);
    if (!isnan(mid)) center(mid);
    z.rebuild = 1;
}

static void draw(void) {
    int64_t t0 = now(CLOCK_MONOTONIC);
    if (t0 - z.ref_at > 500 * MS || z.rebuild) {
        z.ref = reference(&z.h);
        z.ref_at = t0;
    }
    struct term *t = &z.t;
    uint8_t *px = term_canvas(t, z.h.w, z.h.h);
    if (!px) return;
    paint(px, &z.h, z.ref, t->gfx ? t->cell_h / 5.f : .7f);
    term_printf(t, "\033[?2026h");          /* the terminal shows it all at once */
    term_present(t);

    /* price axis: a label every 3 rows, the mid highlighted */
    int img_cols = t->cols - z.axis_w, rows = t->rows - 1, row_px = t->gfx ? t->cell_h : 2;
    double mid = heat_mid(&z.h);
    int mid_row = isnan(mid) ? -1 : (int)((z.h.top - mid) / z.h.dp / row_px);
    for (int r = 0; r < rows; r++) {
        term_printf(t, "\033[%d;%dH\033[0m\033[K", r + 1, img_cols + 1);
        if (z.h.top == 0) continue;            /* no book yet, no prices */
        if (r == mid_row) term_printf(t, "\033[1;30;47m %.*f \033[0m", z.precision, mid);
        else if (r % 3 == 1) term_printf(t, "\033[90m %.*f", z.precision, z.h.top - (r + .5) * row_px * z.h.dp);
    }

    char a[16], b[16], c[16];
    term_printf(t, "\033[%d;1H\033[0;7m\033[K %s ", t->rows, z.name);
    if (z.replay)
        term_printf(t, "| replay %gx%s ", z.speed, z.paused ? " paused" : z.upto == z.tape.n ? " end" : "");
    else
        term_printf(t, "| live | exchange to screen %s, relay to screen %s ", fmt_ns(hist_p50(&z.exch_h) * 1000, a),
                    fmt_ns(hist_p50(&z.screen_h), b));
    term_printf(t, "| %g ms a column | draw %s | %s\033[0m", z.h.dt / 1e6, fmt_ns(hist_p50(&z.draw_h), c),
                z.status[0] ? z.status : "q +- \xe2\x86\x91\xe2\x86\x93 [] f space ,.");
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
}

/* ---- keys */

static void key(const char *k, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char c = k[i];
        if (c == 'q' || c == 3) quit = 1;
        else if (c == '+' || c == '=') { if (z.h.dt > MS) z.h.dt /= 2; z.rebuild = 1; }
        else if (c == '-') { if (z.h.dt < 3600000 * MS) z.h.dt *= 2; z.rebuild = 1; }
        else if (c == ']' || c == '[') {          /* zoom the price, keeping the middle where it is */
            double mid = z.h.top - z.h.h / 2.0 * z.h.dp;
            z.h.dp = c == ']' ? z.h.dp / 2 : z.h.dp * 2;
            center(mid);
        } else if (c == 'f') {
            z.follow = !z.follow;
            if (z.follow && !isnan(heat_mid(&z.h))) center(heat_mid(&z.h));
        } else if (c == ' ' && z.replay) z.paused = !z.paused;
        else if (c == '.' && z.replay) z.speed *= 2;
        else if (c == ',' && z.replay) z.speed /= 2;
        else if (c == '\033' && i + 2 < n && k[i + 1] == '[' && (k[i + 2] == 'A' || k[i + 2] == 'B')) {
            z.h.top += (k[i + 2] == 'A' ? .25 : -.25) * z.h.h * z.h.dp;    /* a quarter screen */
            z.follow = 0;
            z.rebuild = 1;
            i += 2;
        }
        z.dirty = 1;
    }
}

/* ---- render one frame to a file, no terminal: for tests and benchmarks */

static int ppm(const char *out, int w, int h, double at) {
    int64_t end = z.tape.n ? z.tape.ev[0].ts + (int64_t)(at * 1e9) : 0;
    size_t upto = 0;
    while (upto < z.tape.n && (at <= 0 || z.tape.ev[upto].ts <= end)) upto++;
    heat_resize(&z.h, w, h);
    heat_advance(&z.h, &z.tape, upto);
    double mid = heat_mid(&z.h);
    if (isnan(mid)) { fprintf(stderr, "zc: no book at that point\n"); return 1; }
    /* frame where it traded in the window, with some room */
    double lo = mid, hi = mid;
    for (size_t i = 0; i < z.h.ndots; i++)
        if (z.h.dots[i].col > z.h.k - w) {
            if (z.h.dots[i].price < lo) lo = z.h.dots[i].price;
            if (z.h.dots[i].price > hi) hi = z.h.dots[i].price;
        }
    z.h.dp = z.h.book.tick;
    while ((hi - lo) * 1.4 > h * z.h.dp) z.h.dp *= 2;
    mid = (lo + hi) / 2;
    center(mid);
    int64_t t0 = now(CLOCK_MONOTONIC);
    heat_rebuild(&z.h, &z.tape, upto);
    int64_t t1 = now(CLOCK_MONOTONIC);
    uint8_t *px = malloc((size_t)w * h * 3);
    float ref = reference(&z.h);
    int64_t t2 = now(CLOCK_MONOTONIC);
    for (int i = 0; i < 20; i++) paint(px, &z.h, ref, h / 180.f);
    int64_t t3 = now(CLOCK_MONOTONIC);
    FILE *f = fopen(out, "wb");
    if (!f) return 1;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    fwrite(px, 3, (size_t)w * h, f);
    fclose(f);
    printf("zc: %zu events, rebuild %.2f ms, paint %.2f ms (%dx%d), mid %.*f\n", upto, (t1 - t0) / 1e6,
           (double)(t3 - t2) / 20 / 1e6, w, h, z.precision, mid);
    if (getenv("ZC_DEBUG")) {
        int64_t slot = z.h.k % z.h.w;
        const struct ladder *l = &z.h.book;
        printf("top %.2f dp %.4f | best bid %.2f row %d, best ask %.2f row %d | ref %.3f trade avg %.4f dots %zu\n",
               z.h.top, z.h.dp, (l->best[0] + l->base) * l->tick, z.h.best_row[0][slot], (l->best[1] + l->base) * l->tick,
               z.h.best_row[1][slot], ref, z.h.trade_avg, z.h.ndots);
    }
    free(px);
    return 0;
}

static void usage(FILE *f) {
    fprintf(f, "usage: zc [-h host] [-p port] [symbol]      live, from zqd (default binance:BTCUSDT on 127.0.0.1)\n"
               "       zc file.zq                           replay a recording\n"
               "       zc -P out.ppm [-g WxH] [-a secs] file.zq   one frame to a file\n"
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
    make_lut();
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
        int playing = z.replay && !z.paused && z.upto < z.tape.n;
        int wait = z.dirty || playing ? (int)((z.drawn_at + 8 * MS - t) / MS) : 250;
        struct pollfd p[2] = { { 0, POLLIN, 0 }, { z.fd, POLLIN, 0 } };
        poll(p, z.fd >= 0 ? 2 : 1, wait < 0 ? 0 : wait);
        if (p[0].revents & POLLIN) {
            char k[64];
            ssize_t n = read(0, k, sizeof k);
            if (n > 0) key(k, (size_t)n);
        }
        if (z.fd >= 0 && p[1].revents) live_read();
        t = now(CLOCK_MONOTONIC);
        if (!z.replay && z.fd < 0 && t >= z.retry_at) {
            if ((z.fd = dial()) < 0) z.retry_at = t + 1000 * MS;
        }
        if (!z.ready) continue;
        if (resized) { resized = 0; layout(); z.dirty = 1; }

        if (z.replay) {
            if (!z.paused) z.vnow += (int64_t)((t - z.wall) * z.speed);
            z.wall = t;
            while (z.upto < z.tape.n && z.tape.ev[z.upto].ts <= z.vnow) z.upto++;
            if (z.upto == z.tape.n) z.paused = 1;
        } else {
            z.upto = z.tape.n;
        }

        if (z.upto > z.h.cursor && !z.rebuild) heat_advance(&z.h, &z.tape, z.upto), z.dirty = 1;
        double mid = heat_mid(&z.h);
        if (!isnan(mid)) {
            if (z.h.top == 0) { fit_price(mid, z.h.h); layout(); }
            double row = (z.h.top - mid) / z.h.dp;
            if (z.follow && (row < z.h.h * .2 || row > z.h.h * .8)) center(mid);
        }
        if (z.rebuild) {
            heat_rebuild(&z.h, &z.tape, z.upto);
            z.rebuild = 0;
            z.dirty = 1;
            z.ref_at = 0;
        }
        if (z.dirty && now(CLOCK_MONOTONIC) - z.drawn_at >= 8 * MS) draw();
    }
    term_close(&z.t);
    heat_free(&z.h);
    return 0;
}
