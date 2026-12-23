#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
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

#include "font.h"
#include "heat.h"
#include "term.h"

#define MS 1000000LL
#define FRAME (4 * MS)                          /* 250 a second: enough for a 240 Hz screen */

static volatile sig_atomic_t resized = 1, quit;
static void on_winch(int s) { resized = 1; }
static void on_quit(int s) { quit = 1; }

static int64_t now(clockid_t c) {
    struct timespec t;
    clock_gettime(c, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* ---- the axis: digits from a real font (font.h), each label exactly on its price */

static const uint8_t AXIS_BG[3] = { 13, 15, 20 }, AXIS_FG[3] = { 125, 133, 145 }, MID_BG[3] = { 205, 212, 218 },
                     MID_FG[3] = { 13, 15, 20 }, CUR_BG[3] = { 62, 70, 86 }, CUR_FG[3] = { 225, 230, 235 },
                     CROSS[3] = { 84, 93, 110 }, TIP_BG[3] = { 24, 28, 37 }, TIP_FG[3] = { 160, 168, 180 },
                     DOM[2][3] = { { 24, 92, 62 }, { 122, 42, 48 } }, DOM_FEW[3] = { 84, 91, 103 };

static void text(uint8_t *px, int cw, int ch, int x, int y, const char *s, const uint8_t *c, const struct font *f) {
    for (; *s; s++, x += f->w) {
        const char *g = strchr(FONT_CHARS, *s);
        if (!g) continue;
        const char *a = f->g[g - FONT_CHARS];
        for (int j = 0; a[j]; j++) {
            int v = a[j] <= '9' ? a[j] - '0' : a[j] - 'a' + 10;     /* coverage, 0 to 15 */
            int X = x + j % f->w, Y = y - f->up + j / f->w;
            if (!v || X < 0 || Y < 0 || X >= cw || Y >= ch) continue;
            uint8_t *p = px + ((size_t)Y * cw + X) * 3;
            for (int i = 0; i < 3; i++) p[i] = (uint8_t)(p[i] + (c[i] - p[i]) * v / 15);
        }
    }
}

static void rect(uint8_t *px, int cw, int ch, int x, int y, int w, int h, const uint8_t *c) {
    for (int Y = y < 0 ? 0 : y; Y < y + h && Y < ch; Y++)
        for (int X = x < 0 ? 0 : x; X < x + w && X < cw; X++) memcpy(px + ((size_t)Y * cw + X) * 3, c, 3);
}

/* 1, 2, 2.5, 5 times a power of ten: the first that leaves `gap` pixels between labels. Whole ticks. */
static double nice_step(double dp, double gap, double tick) {
    for (double p = tick; p < 1e12; p *= 10) {
        static const double m[] = { 1, 2, 2.5, 5 };
        for (int i = 0; i < 4; i++)
            if (p * m[i] / dp >= gap && (i != 2 || p > tick)) return p * m[i];
    }
    return 1;
}

static int decimals(double step, int max) {
    int d = 0;
    while (d < max && fabs(step * pow(10, d) - round(step * pow(10, d))) > 1e-6 * step * pow(10, d)) d++;
    return d;
}

static int tick_len(const struct font *f) { return f->w / 2 + 1; }
static int axis_width(const struct font *f, int digits) { return tick_len(f) + 4 + digits * f->w + 8; }

/* Labels from x0 on, for a picture whose row 0 is price `top`. */
static void axis_labels(uint8_t *px, int cw, int ch, int x0, double top, double dp, double tick, int precision,
                        const struct font *f) {
    double step = nice_step(dp, f->h * 4.0, tick);
    int d = decimals(step, precision);
    char s[32];
    for (double p = floor(top / step) * step; (top - p) / dp < ch && p > step / 2; p -= step) {
        int y = (int)((top - p) / dp);
        if (y < 0) continue;
        rect(px, cw, ch, x0, y, tick_len(f), 1, AXIS_FG);
        snprintf(s, sizeof s, "%.*f", d, p);
        text(px, cw, ch, x0 + tick_len(f) + 4, y - f->h / 2, s, AXIS_FG, f);
    }
}

/* The mid's box, with some axis background above and below that hides labels it would hit. */
static int box_height(const struct font *f) { return f->h * 3 + 6; }

static void mid_label(uint8_t *px, int cw, int ch, int x0, int y, const char *s, const struct font *f) {
    rect(px, cw, ch, x0, y - box_height(f) / 2, cw - x0, box_height(f), AXIS_BG);
    rect(px, cw, ch, x0, y - (f->h + 6) / 2, cw - x0, f->h + 6, MID_BG);
    text(px, cw, ch, x0 + tick_len(f) + 4, y - f->h / 2, s, MID_FG, f);
}

/* The time axis: how far apart labels are, so there's always some room between them. dt is ns per
 * pixel, fw how wide a letter is. */
static int time_digits(int64_t step) { return step % (100 * MS) == 0 ? 1 : step % (10 * MS) == 0 ? 2 : 3; }
static int64_t time_step(double dt, int fw) {
    static const int64_t ms[] = { 1, 2, 5, 10, 20, 50, 100, 200, 500 }, s[] = { 1, 2, 5, 10, 15, 30, 60, 120, 300, 600,
                                  900, 1800, 3600, 7200, 10800, 21600, 43200 };
    for (size_t i = 0; i < sizeof ms / sizeof *ms; i++)
        if ((double)(ms[i] * MS) / dt >= (14 + time_digits(ms[i] * MS)) * fw) return ms[i] * MS;
    for (size_t i = 0; i < sizeof s / sizeof *s; i++)
        if ((double)(s[i] * 1000 * MS) / dt >= (s[i] < 60 ? 13 : 10) * fw) return s[i] * 1000 * MS;
    return 86400 * 1000 * MS;
}

/* The local time, as exact as steps of `step` need. A day starts with its date. */
static void time_text(char *s, size_t cap, int64_t ts, int64_t step, int date) {
    time_t sec = ts / 1000000000;
    struct tm tm;
    localtime_r(&sec, &tm);
    int midnight = date && !tm.tm_hour && !tm.tm_min && !tm.tm_sec && ts % (1000 * MS) == 0;
    size_t n = strftime(s, cap, midnight ? "%Y-%m-%d" : step >= 60000 * MS ? "%H:%M" : "%H:%M:%S", &tm);
    if (midnight || step >= 1000 * MS) return;
    int d = time_digits(step), frac = (int)(ts / MS % 1000);
    snprintf(s + n, cap - n, ".%0*d", d, d == 1 ? frac / 100 : d == 2 ? frac / 10 : frac);
}

/* The first label at or after ts: they're at round local times. */
static int64_t time_first(int64_t ts, int64_t step) {
    time_t sec = ts / 1000000000;
    struct tm tm;
    localtime_r(&sec, &tm);
    int64_t off = (int64_t)tm.tm_gmtoff * 1000000000;
    return (ts + off + step - 1) / step * step - off;
}

/* The heatmap's rows on screen, from its ring of columns: two copies a row. */
static void paint(uint8_t *px, int cw, const struct heat *h, const uint8_t *from) {
    int w = h->w;
    size_t s0 = (size_t)((h->k + 1) % w), right = (size_t)w - s0;
    for (int y = 0; y < h->h; y++) {
        uint8_t *dst = px + (size_t)y * cw * 3;
        const uint8_t *src = from + (size_t)(h->view + y) * w * 3;
        memcpy(dst, src + s0 * 3, right * 3);
        memcpy(dst + right * 3, src, s0 * 3);
    }
}

/* ---- stats for the status bar: the middle of the last 512, or the worst */

#define WIN 512
struct win { float v[WIN]; int n, i; };
static void win_add(struct win *w, double x) {
    w->v[w->i] = (float)x;
    w->i = (w->i + 1) % WIN;
    if (w->n < WIN) w->n++;
}
static int cmp_float(const void *a, const void *b) {
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}
static double win_p50(const struct win *w) {
    float c[WIN];
    if (!w->n) return 0;
    memcpy(c, w->v, (size_t)w->n * sizeof *c);
    qsort(c, (size_t)w->n, sizeof *c, cmp_float);
    return c[w->n / 2];
}
static double win_max(const struct win *w) {
    float m = 0;
    for (int i = 0; i < w->n; i++) if (w->v[i] > m) m = w->v[i];
    return m;
}
static const char *fmt_ns(double ns, char *b) {
    if (ns < 1e6) snprintf(b, 16, "%.0f µs", ns / 1e3);
    else snprintf(b, 16, "%.1f ms", ns / 1e6);
    return b;
}

/* 25 ms, 1.5 s, 4 min, 1h 20m */
static const char *fmt_dur(int64_t ns, char *b) {
    double s = ns / 1e9;
    if (s < 1) snprintf(b, 32, "%g ms", ns / 1e6);
    else if (s < 60) snprintf(b, 32, "%g s", round(s * 10) / 10);
    else if (s < 3600) snprintf(b, 32, "%d min", (int)(s / 60 + .5));
    else snprintf(b, 32, "%dh %dm", (int)(s / 3600), (int)(s / 60) % 60);
    return b;
}

/* ---- state */

static struct {
    struct term t;
    struct heat h;
    struct tape tape;
    const struct font *font;
    int ready, dirty, rebuild, axis_cols;

    /* where the view is going: it glides there */
    int live, fit, refit;       /* right edge on now; price range fits what's on screen */
    int by_hand;                /* you zoomed, it didn't by itself */
    int64_t end;                /* the column at the right edge */
    double et, vt;              /* where end and view are headed */
    int held[4];                /* arrow keys down (kitty tells us when they're let go) */
    double owed[4];             /* a tap still slides this far, in screens */
    int64_t held_seen[4], nav_at;
    int mx, my, over, drag;     /* the mouse, in columns and rows: what it's over, is the button down */
    double drag_x, drag_y;      /* dragged so far without letting go of now, or of the fitted price */
    double tick;
    int64_t dt;                 /* -d */
    int precision;
    char name[64], base[16], note[128], bar[1536], stats[1024];
    int dom, dom_cols;          /* the ladder: wanted, and how wide it is */
    int contrast;               /* steps from the usual */
    int64_t sec;                /* the clock */
    int help, help_on;          /* the window with the keys: wanted, and on screen */
    int64_t started, ref_at, drawn_at, stats_at, began;  /* began: this frame, all the work for it included */
    struct win frame_w, screen_w, exch_w;

    /* live */
    const char *host, *port, *symbol;
    int fd, synced, loading;    /* loading: getting history, not drawing yet */
    char *buf;
    size_t len, cap;
    uint64_t seq;
    int64_t retry_at, heard_at, pending_recv, pending_exch, last_ts, last_arrival;
    int64_t ahead, fast[2], fast_at;    /* the exchange's clock minus ours, see clock_live */
    int timed;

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
    const char *d = memmem(json, n, "\"description\":\"", 15);      /* "BTC/USDT": sizes are in BTC */
    if (d) snprintf(z.base, sizeof z.base, "%.*s", (int)strcspn(d + 15, "/\""), d + 15);
    heat_init(&z.h, isnan(z.tick) ? 0.01 : z.tick);
    if (z.dt > 0) z.h.dt = z.dt;
    z.ready = 1;
    resized = 1;
}

/* ---- zoom steps */

static double dp_snap(double want) {            /* the nearest step there is */
    int64_t band;
    int px;
    return heat_snap(&z.h, want, &band, &px);
}

static double dp_step(double dp, int out) {     /* about 1.25x, or whatever's next */
    for (double f = 1.2; f < 4; f += .1) {
        double to = dp_snap(out ? dp * f : dp / f);
        if (fabs(to / dp - 1) > 1e-6) return to;
    }
    return dp;
}

static int64_t dt_step(int64_t dt, int out) {   /* 1 1.5 2 2.5 3 4 5 6 8 10 ms ... about 1.25x */
    static const double M[] = { 1, 1.5, 2, 2.5, 3, 4, 5, 6, 8 };
    double ms = dt / 1e6, pick = ms;
    for (double p = 1; p <= 1e6; p *= 10)
        for (int i = 0; i < 9; i++) {
            double v = M[i] * p;
            if (out && v > ms * 1.001 && pick == ms) pick = v;
            if (!out && v < ms * .999) pick = v;
        }
    if (pick > 3600000) pick = 3600000;
    return (int64_t)(pick * 1e6);
}

static void center(double price) {
    heat_center(&z.h, price);
    z.vt = z.h.view;
    z.rebuild = 1;
}

/* Fit the price range on screen with 10% to spare top and bottom. It only re-zooms when it's
 * clearly off (over 90% or under 40% of the height) and otherwise just slides, so it doesn't
 * keep jumping. Outgrown, it leaves more room (70%): a move that keeps going would need
 * another re-zoom, and each one redraws everything. */
static void fit_to(double lo, double hi, int force) {
    struct heat *h = &z.h;
    double range = hi - lo;
    int big = range > 0.9 * h->h * h->dp;
    /* no closer than a tick a row, but some coins only cost 40 ticks: for them 2%, or 40 ticks */
    double closest = fmin(h->book.tick, fmax(0.02 * hi, 40 * h->book.tick) / h->h);
    double want = dp_snap(fmax(range / (big && !force ? 0.7 : 0.8) / h->h, closest));
    double top = h->top - z.vt * h->dp, r_hi = (top - hi) / h->dp, r_lo = (top - lo) / h->dp;
    int small = range < 0.4 * h->h * h->dp && want < h->dp;
    int off = r_hi < 0.05 * h->h || r_lo > 0.95 * h->h;
    if ((force || big || small) && fabs(want - h->dp) > h->book.tick * 1e-6) {
        heat_zoom(h, want);
        center((lo + hi) / 2);
        return;
    }
    if (force || off || big) z.vt = (h->top - (lo + hi) / 2) / h->dp - h->h / 2.0;
}

static void fit(int force) {
    double lo, hi;
    if (z.h.top && heat_range(&z.h, &lo, &hi)) fit_to(lo, hi, force);
}

/* Where the trades went in columns end-w+1..end, from the tape: zoomed in time, that's known
 * before the heatmap is drawn, so it's drawn once, fitted. The book hugs the trades. */
static int trade_range(int64_t end, double *lo, double *hi) {
    const struct zq_event *ev = z.tape.ev;
    int64_t dt = z.h.dt, t0 = (end - z.h.w + 1) * dt, t1 = (end + 1) * dt;
    size_t a = 0, b = z.upto;
    while (a < b) {                             /* ts is in order, give or take a few ms */
        size_t m = (a + b) / 2;
        if (ev[m].ts < t0) a = m + 1;
        else b = m;
    }
    double l = INFINITY, u = -INFINITY;
    for (size_t i = a; i < z.upto && ev[i].ts < t1; i++) {
        if (zq_action(&ev[i]) != ZQ_T) continue;
        l = ev[i].price < l ? ev[i].price : l;
        u = ev[i].price > u ? ev[i].price : u;
    }
    if (!(l <= u)) return 0;
    *lo = l, *hi = u;
    return 1;
}

/* ---- live */

#define STALE (5000 * MS)       /* nothing new for this long: say so, and stop the clock */

static int dial(void) {
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *res;
    if (getaddrinfo(z.host, z.port, &hints, &res)) return -1;
    int fd = -1;
    for (struct addrinfo *ai = res; ai && fd < 0; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        struct timeval most = { .tv_sec = 1 };          /* connect stops the chart: not for long */
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &most, sizeof most);
        if (fd >= 0 && connect(fd, ai->ai_addr, ai->ai_addrlen)) { close(fd); fd = -1; }
    }
    freeaddrinfo(res);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    /* all the history it has, or after losing it, what we missed (the clocks can be a bit off) */
    long long secs = z.last_ts ? (now(CLOCK_REALTIME) - z.last_ts) / 1000000000 + 10 : 1000000;
    char sub[160];
    int n = snprintf(sub, sizeof sub, "{\"op\": \"sub\", \"symbols\": [\"%s\"], \"history\": %lld}\n", z.symbol, secs);
    if (write(fd, sub, n) != n) { close(fd); return -1; }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    z.heard_at = now(CLOCK_MONOTONIC);
    return fd;
}

/* The history is in: show it. The heatmap may hold columns from before it, so it starts over. */
static void loaded(void) {
    if (!z.loading) return;
    z.loading = 0;
    z.rebuild = z.h.top != 0;
    z.dirty = 1;
}

static void lost(const char *why) {
    if (z.fd >= 0) close(z.fd);
    z.fd = -1;
    z.len = 0;
    z.synced = 0;
    z.retry_at = now(CLOCK_MONOTONIC) + 1000 * MS;
    snprintf(z.note, sizeof z.note, "%s, reconnecting", why);
    z.dirty = 1;
    loaded();
}

/* The right edge is the time at the exchange: ours plus `ahead`. Some messages take longer to get
 * here than others, so that goes by the fastest ones, of the last 5 to 10 seconds. Going by the
 * newest made the chart jump back whenever one was slow. */
#define FAST (5000 * MS)

static void clock_heard(int64_t ts) {
    int64_t d = ts - z.heard_at;
    if (!z.timed) z.fast[0] = z.fast[1] = z.ahead = d, z.timed = 1;
    if (z.heard_at - z.fast_at > FAST) z.fast[0] = z.fast[1], z.fast[1] = d, z.fast_at = z.heard_at;
    if (d > z.fast[1]) z.fast[1] = d;
    if (d > z.ahead) z.ahead = d;               /* so what came in shows right away */
}

/* t is now, passed is since the last time. Slower messages lately: it runs 5% slower until it fits,
 * which nobody sees, and never goes back. */
static int64_t clock_live(int64_t t, int64_t passed) {
    int64_t fast = z.fast[0] > z.fast[1] ? z.fast[0] : z.fast[1], wall = now(CLOCK_REALTIME), quiet = wall - z.last_arrival;
    if (!z.last_ts) return 0;
    if (!z.timed) z.ahead = wall - t;           /* only history so far: our own clock is close */
    else if (z.ahead > fast) z.ahead -= z.ahead - fast < passed / 20 ? z.ahead - fast : passed / 20;
    int64_t c = t + z.ahead - (quiet > STALE ? quiet - STALE : 0);
    return c > z.last_ts ? c : z.last_ts;
}

/* History starts with the full book at some point. After a reconnect that's before we lost the
 * relay, so it replaces the end of the tape, and the hole's gone. */
static void history_from(int64_t ts) {
    size_t n = z.tape.n;
    while (n && z.tape.ev[n - 1].ts >= ts) n--;
    z.tape.n = n;
    heat_cut(&z.h, n);
    z.loading = 1;
}

static void frame(const struct zq_frame *f, const char *p) {
    if (f->type == ZQ_SYMBOL) set_symbol(p, f->count);
    if (f->type == ZQ_ERROR) snprintf(z.note, sizeof z.note, "relay: %.*s", (int)(f->count > 100 ? 100 : f->count), p);
    if (f->type == ZQ_HEARTBEAT) {              /* quiet, but the exchange is there? By the relay's clock, not ours */
        int64_t heard = now(CLOCK_REALTIME) - (f->ts_send - f->ts_recv);
        if (z.last_arrival && heard > z.last_arrival) z.last_arrival = heard;
        loaded();
    }
    int old = f->type == ZQ_HISTORY;
    if ((f->type != ZQ_EVENTS && !old) || !f->count) return;
    struct zq_event first;
    memcpy(&first, p, sizeof first);
    if (!z.synced) {
        if (zq_action(&first) != ZQ_R) return;
        if (old) history_from(first.ts);
        z.synced = 1;
        z.note[0] = 0;
    } else if (!old && f->seq != z.seq + 1) {
        lost("missed a frame");
        return;
    }
    /* the relay lost the exchange and has it back: what's drawn since then wasn't the book */
    if (!old && z.h.top && z.tape.n && zq_action(&first) == ZQ_R) z.rebuild = 1;
    z.seq = f->seq;
    if (tape_add(&z.tape, (const struct zq_event *)p, f->count)) { lost("out of memory"); return; }
    const struct zq_event *e = z.tape.ev + z.tape.n - f->count;     /* p may not be aligned */
    int64_t ts = e[0].ts;
    for (uint32_t i = 1; i < f->count; i++)
        if (e[i].ts > ts) ts = e[i].ts;
    if (ts > z.last_ts) z.last_ts = ts;
    if (!old && !(zq_flags(e) & ZQ_SNAPSHOT)) clock_heard(ts);
    z.last_arrival = now(CLOCK_REALTIME);
    if (!old || z.last_arrival - z.last_ts < 1000 * MS) loaded();       /* live, or as good as */
    if (!old && !z.pending_recv && !(zq_flags(e) & ZQ_SNAPSHOT)) {      /* the oldest frame not on screen yet */
        z.pending_recv = f->ts_recv;
        z.pending_exch = e[f->count - 1].ts;
    }
    z.dirty = 1;
}

/* Every whole frame in the buffer. */
static void frames(void) {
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

static void live_read(void) {
    while (z.fd >= 0) {
        if (z.cap - z.len < 1 << 16) {
            z.cap = z.cap ? z.cap * 2 : 1 << 20;
            z.buf = realloc(z.buf, z.cap);
        }
        ssize_t r = recv(z.fd, z.buf + z.len, z.cap - z.len, 0);
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (r <= 0) { lost("relay gone"); return; }
        z.len += (size_t)r;
        z.heard_at = now(CLOCK_MONOTONIC);
        frames();
    }
}

/* Leave it open for a week and it still fits in memory: past TAPE_MAX the oldest events go. */
#define TAPE_MAX ((size_t)8 << 20)              /* 256 MB, about 5 hours of BTCUSDT on a normal day */

static void trim(void) {
    if (z.replay || z.tape.n <= TAPE_MAX) return;
    size_t n = heat_trim(&z.h, z.tape.n - TAPE_MAX);
    tape_trim(&z.tape, n);
    if (n && !z.live) z.rebuild = 1;            /* could have been looking at those */
    if (z.tape.n > TAPE_MAX * 3 / 2) z.live = 1;    /* parked in the past for hours: nothing newer has a
                                                     * checkpoint to start from until it's been drawn */
}

/* ---- kitty: the terminal keeps the heatmap as strips SW columns wide. A frame sends only
 * the columns that changed and moves the strips; scrolling up and down only moves them. */

#define SW 64
#define TILES 60                                /* at most: 128 columns each, more on a huge screen */
enum { IMG_AXIS = 2, IMG_MID, IMG_GLIDE_AXIS, IMG_ACROSS, IMG_DOWN, IMG_TIP, IMG_CUR, IMG_CUR_TIME, IMG_CLOCK, IMG_DOM,
       IMG_PIC = 20, IMG_TILE = 40, IMG_STRIP = 100, IMG_TIME = 1000 };
/* This far down, images are under text that has a background: the window with the keys is text. */
enum { Z_CHART = INT32_MIN / 2 - 10, Z_GLIDE, Z_MARKS, Z_CROSS, Z_MID, Z_CUR, Z_TIP,
       Z_TIME = -2, Z_CUR_TIME };       /* the time axis has a background: these are over it */
#define TIMES 64                                /* labels on the time axis, at most */

static struct {
    int strips, split;          /* how many; the one the ring's seam cuts in two */
    int band_lo, band_hi;       /* rows kitty has right, for every column */
    int64_t s0;                 /* slot of the oldest column, at the left edge */
    int view, axis_view, mid_y, img_cols, ax_w;
    int side_w, ax_col;         /* the ladder and the axis together, px. The axis starts at this cell */
    double axis_top, axis_dp;
    int dom_w, dom_on, dom_view;        /* the ladder: how wide (0: off), does kitty have it, and from which row */
    double dom_top, dom_dp;
    uint8_t *dom;
    struct dom_row *dom_has;
    char mid[32], cur[32];
    uint8_t *axis, *box;
    int next;                   /* strips from here on are out of date: they get sent while a glide covers them */
    char tile[TILES];           /* which ones kitty has */
    int gliding, lines, mx, my, cur_y;  /* what kitty has: the glide, the cross and where it is */
    struct { int n, x, y; char s[4][48]; } tip;     /* the box by the mouse: n lines */
    struct { char s[16]; int64_t ts; int x; } time[TIMES];      /* labels on the time axis. No text: none */
    char cur_time[16], clock[16];
    int cur_x;
} g;

static struct cam cam_heat(void) {
    return (struct cam){ z.h.top - z.h.view * z.h.dp, z.h.dp, (double)(z.h.k + 1) * (double)z.h.dt, (double)z.h.dt };
}

/* Zooming glides: kitty stretches a picture, so a frame of it costs next to nothing, while the
 * camera moves to where the heatmap already is. Every step on the way leaves a picture, and what
 * shows is the sharpest one that has all of what the camera sees. It's only the heatmap: the best
 * bid/ask and the trades go on top at their real size, every frame. */
#define GLIDE (140 * MS)
#define PICS 8

struct pic {
    int on, wide, tall;         /* does kitty have it, and its size: it can be more than the screen */
    struct cam cam;             /* its top and the right edge of what was there: more columns after that */
    struct marks marks;         /* for the time that's not in the heatmap any more */
};

static struct {
    int on, shown, last;        /* which picture shows, and which one is the newest */
    int64_t t0;
    struct cam from, at;        /* where it started and where it is */
    struct pic pic[PICS];
    struct marks is;
    uint8_t *px, *axis, *tile;
} glide = { .shown = -1 };

static struct { double top, dp; int64_t dt; int view; struct cam cam; } seen;   /* the last frame drawn */

static struct cam cam(void) { return glide.on ? glide.at : cam_heat(); }

static void tiles_forget(void) {
    for (int j = 0; j < TILES; j++)
        if (g.tile[j]) term_forget(&z.t, IMG_TILE + j), g.tile[j] = 0;
}

static void pics_forget(void) {
    for (int i = 0; i < PICS; i++)
        if (glide.pic[i].on) term_forget(&z.t, IMG_PIC + i), glide.pic[i].on = 0;
    glide.shown = -1;
}

static void gfx_forget_all(void) {
    pics_forget();
    for (int j = 0; j < g.strips; j++) term_forget(&z.t, IMG_STRIP + j);
    for (unsigned id = IMG_AXIS; id <= IMG_DOM; id++) term_forget(&z.t, id);
    for (int i = 0; i < TIMES; i++)
        if (g.time[i].s[0]) term_forget(&z.t, IMG_TIME + i), g.time[i].s[0] = 0;
    tiles_forget();
    g.strips = 0;
    g.split = -1;
    g.gliding = g.lines = g.dom_on = glide.on = 0;
    g.mx = g.my = g.cur_x = g.cur_y = -1;
    g.cur[0] = g.cur_time[0] = g.clock[0] = 0;
    g.tip.n = 0;
}

/* columns sx.. of a strip, sw wide, at x pixels from the left */
static void strip_at(unsigned id, unsigned pid, int x, int sx, int sw) {
    term_place(&z.t, id, pid, x / z.t.cell_w + 1, 1, x % z.t.cell_w, 0, sx, z.h.view, sw, z.h.h, Z_CHART);
}

/* rows r0..r1-1 of strips from..to-1 */
static void send_rows(int from, int to, int r0, int r1) {
    struct heat *h = &z.h;
    size_t stride = (size_t)h->w * 3;
    for (int j = from; j < to && r0 < r1; j++)
        term_image(&z.t, IMG_STRIP + j, h->comp + r0 * stride + (size_t)j * SW * 3, stride,
                   j * SW + SW <= h->w ? SW : h->w - j * SW, r1 - r0, 1, 0, r0);
}

static void strips_draw(int what, const struct span *changed) {
    struct heat *h = &z.h;
    struct term *t = &z.t;
    int w = h->w, n = (w + SW - 1) / SW, moved = 0;
    size_t stride = (size_t)w * 3;
    /* kitty gets the rows on screen and an eighth of a screen either side, not all 3 screens
     * kept: a full redraw sends a third. Scrolling past that sends the rows it reaches. */
    int pad = h->h / 8, want_lo = h->view - pad, want_hi = h->view + h->h + pad;
    if (want_lo < 0) want_lo = 0;
    if (want_hi > h->hb) want_hi = h->hb;
    if (g.strips != n) {                        /* new images, all of it */
        gfx_forget_all();
        for (int j = 0; j < n; j++)
            term_image(t, IMG_STRIP + j, h->comp + (size_t)j * SW * 3, stride, j * SW + SW <= w ? SW : w - j * SW, h->hb,
                       0, 0, 0);
        g.strips = n;
        g.band_lo = 0;
        g.band_hi = h->hb;
        g.next = n;
        g.axis_top = NAN;
        moved = 1;
    } else if (what == 2) {                     /* everything changed */
        g.next = 0;
        g.band_lo = want_lo;
        g.band_hi = want_hi;
    } else for (int i = 0; what && i < 2; i++) {        /* only what changed: a column or a few */
        int64_t hi = changed[i].hi;
        for (int64_t k = changed[i].lo; k <= hi;) {
            int slot = (int)(k % w), j = slot / SW, end = j * SW + SW < w ? j * SW + SW : w;
            int run = end - slot < hi - k + 1 ? end - slot : (int)(hi - k + 1);
            if (j < g.next)
                term_image(t, IMG_STRIP + j, h->comp + (size_t)g.band_lo * stride + (size_t)slot * 3, stride, run,
                           g.band_hi - g.band_lo, 1, slot - j * SW, g.band_lo);
            k += run;
        }
    }
    if (g.next < n) {                           /* a few a frame under a glide, or the rest at once */
        int to = glide.on ? g.next + 1 + n / 20 : n;
        if (to > n) to = n;
        send_rows(g.next, to, g.band_lo, g.band_hi);
        g.next = to;
    }
    if (h->view < g.band_lo || h->view + h->h > g.band_hi) {   /* scrolled off what kitty has */
        if (want_hi < g.band_lo || want_lo > g.band_hi) {
            send_rows(0, n, want_lo, want_hi);
            g.band_lo = want_lo;
            g.band_hi = want_hi;
            g.next = n;
        } else {
            if (want_lo < g.band_lo) send_rows(0, g.next, want_lo, g.band_lo), g.band_lo = want_lo;
            if (want_hi > g.band_hi) send_rows(0, g.next, g.band_hi, want_hi), g.band_hi = want_hi;
        }
    }
    int64_t s0 = (h->k + 1) % w;
    if (moved || s0 != g.s0 || h->view != g.view) {
        int split = -1;
        for (int j = 0; j < n; j++) {
            int a = j * SW, b = a + SW < w ? a + SW : w, s = (int)s0;
            if (s > a && s < b) {               /* the newest columns wrap round to the right edge */
                strip_at(IMG_STRIP + j, 1, 0, s - a, b - s);
                strip_at(IMG_STRIP + j, 2, w - (s - a), 0, s - a);
                split = j;
            } else {
                strip_at(IMG_STRIP + j, 1, (a - s + w) % w, 0, b - a);
            }
        }
        if (g.split >= 0 && g.split != split) term_unplace(t, IMG_STRIP + g.split, 2);
        g.split = split;
        g.s0 = s0;
        g.view = h->view;
    }

    /* the axis: drawn for all the rows kept, so scrolling only moves it */
    if (h->top != g.axis_top || h->dp != g.axis_dp) {
        rect(g.axis, g.ax_w, h->hb, 0, 0, g.ax_w, h->hb, AXIS_BG);
        axis_labels(g.axis, g.ax_w, h->hb, 0, h->top, h->dp, h->book.tick, z.precision, z.font);
        term_forget(t, IMG_AXIS);
        term_image(t, IMG_AXIS, g.axis, (size_t)g.ax_w * 3, g.ax_w, h->hb, 0, 0, 0);
        g.axis_top = h->top;
        g.axis_dp = h->dp;
        g.axis_view = -1;
    }
    if (h->view != g.axis_view) {
        term_place(t, IMG_AXIS, 1, g.ax_col, 1, 0, 0, 0, h->view, g.ax_w, h->h, Z_CHART);
        g.axis_view = h->view;
    }
}

/* A picture for the glide: what the heatmap has on screen now, without anything on it. The market
 * goes on while it's used, so the book as it is goes on to the right of it for 0.4 s. to: the row
 * at the top is about to be this one. */
static void glide_picture(double to) {
    struct heat part = z.h, *h = &part;
    int64_t pad = 400 * MS / h->dt + 2;
    if (pad > h->w / 4) pad = h->w / 4;
    int w = h->w + (int)pad, more = (int)fmax(fmin(lround(to) - h->view, h->h / 2), -h->h / 2);
    if (h->view + more < 0) more = -h->view;
    if (h->view + h->h + more > h->hb) more = h->hb - h->h - h->view;
    if (more < 0) h->view += more;
    h->h += abs(more);
    uint8_t *px = term_image_mem(&z.t, w, h->h);        /* drawn where kitty reads it, if it can */
    if (!px) px = glide.px;
    paint(px, w, h, h->pix);
    for (int y = 0; y < h->h; y++) {
        uint8_t *p = px + ((size_t)y * w + h->w) * 3;
        for (int x = 0; x < pad; x++) memcpy(p + x * 3, p - 3, 3);
    }
    glide.last = (glide.last + 1) % PICS;
    if (glide.last == glide.shown) glide.last = (glide.last + 1) % PICS;
    struct pic *p = &glide.pic[glide.last];
    marks_take(&p->marks, h);
    p->cam = cam_heat();
    p->cam.top = h->top - h->view * h->dp;
    p->wide = w, p->tall = h->h;
    p->on = 1;
    if (px != glide.px) term_image_send(&z.t, IMG_PIC + glide.last);
    else term_image(&z.t, IMG_PIC + glide.last, px, (size_t)w * 3, w, h->h, 0, 0, 0);
}

/* The part of a picture the camera sees, in its pixels. */
struct view { double l, r, u, d; };
static struct view view_of(const struct pic *p, const struct cam *c) {
    double r = z.h.w - (p->cam.right - c->right) / p->cam.dt, u = (p->cam.top - c->top) / p->cam.dp;
    return (struct view){ r - z.h.w * c->dt / p->cam.dt, r, u, u + z.h.h * c->dp / p->cam.dp };
}

/* The sharpest picture with all of that in it, a pixel or two aside. If there's none: the one
 * that misses the least. */
static int pic_for(const struct cam *c) {
    int best = -1;
    double least = INFINITY;
    for (int i = 0; i < PICS; i++) {
        const struct pic *p = &glide.pic[i];
        if (!p->on) continue;
        struct view v = view_of(p, c);
        double sx = p->cam.dt / c->dt, sy = p->cam.dp / c->dp;      /* how far it's stretched */
        double miss = fmax(fmax(-v.l, v.r - p->wide) * sx, fmax(-v.u, v.d - p->tall) * sy);
        double score = miss > 1.5 ? 1e6 + miss : sx * sy;
        if (score < least) least = score, best = i;
    }
    return best;
}

/* The heatmap has to be redrawn. If that's a zoom, glide there. */
static void rebuild(void) {
    struct heat *h = &z.h;
    double lo, hi;                              /* zoomed in time and fitted: the price fits right away */
    if (z.fit && z.by_hand && h->top && h->dt != seen.dt && trade_range(z.end, &lo, &hi)) fit_to(lo, hi, 1);
    int zoomed = g.strips && glide.px && (h->dt != seen.dt || h->dp != seen.dp);
    if (z.live && !z.by_hand && !glide.on) zoomed = 0;      /* price outgrew the screen: no time for that */
    struct cam from = glide.on ? glide.at : seen.cam;
    int in = (double)h->dt < seen.cam.dt || h->dp < seen.cam.dp;
    if (zoomed && in && !glide.on) {            /* it's still there, the numbers it was drawn with aren't */
        double top = h->top, dp = h->dp;
        int64_t dt = h->dt;
        int view = h->view;
        h->top = seen.top, h->dp = seen.dp, h->dt = seen.dt, h->view = seen.view;
        glide_picture(h->view);
        h->top = top, h->dp = dp, h->dt = dt, h->view = view;
    }
    heat_rebuild(h, &z.tape, z.upto, z.end);
    z.rebuild = 0;
    z.dirty = 1;
    if (!zoomed) return;
    if (z.fit) fit(0);                          /* there's more time or less on screen: go right to where that fits */
    if (z.rebuild) heat_rebuild(h, &z.tape, z.upto, z.end), z.rebuild = 0;
    struct cam to = cam_heat();                 /* somewhere else entirely (f, from the past): just go */
    glide.on = fabs(to.right - from.right) < h->w * fmax(to.dt, from.dt) / 2 &&
               fabs(to.top - from.top) < h->h * fmax(to.dp, from.dp) / 2;
    if (!glide.on) return;
    glide_picture(z.vt);
    glide.from = glide.at = from;
    glide.t0 = now(CLOCK_MONOTONIC);
}

static void glide_move(void) {
    double p = (double)(now(CLOCK_MONOTONIC) - glide.t0) / GLIDE;
    if (p >= 1) { glide.on = 0; return; }
    p = 1 - (1 - p) * (1 - p) * (1 - p);        /* fast, then slowing down */
    struct cam a = glide.from, b = cam_heat();
    glide.at = (struct cam){ a.top + (b.top - a.top) * p, a.dp + (b.dp - a.dp) * p,
                             a.right + (b.right - a.right) * p, a.dt + (b.dt - a.dt) * p };
}

/* ---- the ladder (DOM): what's in the book at the right edge, next to the heatmap it's from. A row
 * is a few bands, so it's tall enough for a number and starts at a round price. */

struct dom_row { float side[2], full; int bar[2]; char s[16]; };        /* bids and asks, and how long the bars are */

static struct {
    float (*side)[2];           /* what's in the rows on screen */
    int bands, first, n;        /* per row, in the first row (the top cuts it off), and how many rows */
    int64_t ticks;              /* a row covers */
    float full;                 /* this much is a full bar */
    double unit;                /* 1, a thousand, a million...: the same for all, so they compare */
    int d;                      /* and as many decimals */
    char letter[2];
} dom;

static int dom_top(int r) { return r ? (dom.first + (r - 1) * dom.bands) * z.h.px : 0; }
static int dom_first(int row) {                 /* which one is at this row of what's kept */
    int b = row / z.h.px - dom.first;
    return b < 0 ? 0 : b / dom.bands + 1;
}
static void dom_sizes(int r, float side[2]) {
    heat_sizes(&z.h, r ? dom.first + (r - 1) * dom.bands : 0, r ? dom.bands : dom.first, side);
}

/* Rows at least `tall`, and what a full bar is: the third biggest on screen, so one wall doesn't
 * make the rest too small to see. It only changes when it's clearly off. */
static void dom_scale(int tall) {
    const struct heat *h = &z.h;
    int64_t ticks = 0;
    for (int64_t p = 1; !ticks; p *= 10)
        for (int i = 0; i < 3 && !ticks; i++) {
            int64_t s = p * (i ? i == 1 ? 2 : 5 : 1);
            if (s % h->band == 0 && s / h->band * h->px >= tall) ticks = s;
        }
    if (ticks != dom.ticks) dom.full = 0;
    dom.ticks = ticks;
    dom.bands = (int)(ticks / h->band);
    dom.first = (int)(llround(h->top / h->book.tick) % ticks / h->band);
    dom.n = 1 + (h->nb - dom.first + dom.bands - 1) / dom.bands;
    float most[3] = { 0 };
    for (int r = dom_first(h->view); r < dom.n && dom_top(r) < h->view + h->h; r++) {
        dom_sizes(r, dom.side[r]);
        float v = dom.side[r][0] + dom.side[r][1];
        for (int i = 0; i < 3; i++)
            if (v > most[i]) { float was = most[i]; most[i] = v; v = was; }
    }
    float v = most[2] > 0 ? most[2] : most[0];
    if (v <= 0 || (v < dom.full * 1.3f && v > dom.full * .6f)) return;
    dom.full = v;
    static const char letters[] = " kmb";
    int l = 0;
    for (dom.unit = 1; l < 3 && v / dom.unit >= 1e4; l++) dom.unit *= 1000;
    dom.letter[0] = l ? letters[l] : 0;
    dom.d = 3 - (int)floor(log10(v / dom.unit));
    dom.d = dom.d < 0 ? 0 : dom.d > 5 ? 5 : dom.d;
}

static struct dom_row dom_row(const float side[2], int w) {
    struct dom_row o = { .side = { side[0], side[1] }, .full = dom.full };
    for (int s = 0; s < 2; s++) {
        float len = side[s] / dom.full * (float)w;
        o.bar[s] = side[s] <= 0 ? 0 : len >= (float)w ? w : len < 1 ? 1 : (int)len;
    }
    if (side[0] + side[1] > 0)
        snprintf(o.s, sizeof o.s, "%.*f%s", dom.d, (double)(side[0] + side[1]) / dom.unit, dom.letter);
    return o;
}

/* One row, from y0 to y1. Where bids and asks meet it's half and half. */
static void dom_paint(uint8_t *px, int cw, int ch, int y0, int y1, const struct dom_row *o) {
    const struct font *f = z.font;
    int w = g.dom_w, tall = y1 - y0 - 1, both = o->bar[0] && o->bar[1], half = both ? tall / 2 : 0;
    rect(px, cw, ch, 0, y0, w, y1 - y0, AXIS_BG);
    rect(px, cw, ch, 0, y0, o->bar[ZQ_ASK], both ? half : tall, DOM[ZQ_ASK]);
    rect(px, cw, ch, 0, y0 + half, o->bar[ZQ_BID], tall - half, DOM[ZQ_BID]);
    if (tall >= f->h + 2)
        text(px, cw, ch, w - ((int)strlen(o->s) + 1) * f->w, y0 + (tall - f->h) / 2, o->s,
             o->bar[0] == w || o->bar[1] == w ? CUR_FG : o->bar[0] > 1 || o->bar[1] > 1 ? TIP_FG : DOM_FEW, f);
}

/* Zooming: every row where its price is right now. */
static void dom_glide(const struct cam *c) {
    const struct heat *h = &z.h;
    dom_scale(z.font->h + 5);
    for (int r = 0; r < dom.n; r++) {
        int y0 = (int)floor((h->top - dom_top(r) * h->dp - c->top) / -c->dp + .5);
        int y1 = (int)floor((h->top - dom_top(r + 1) * h->dp - c->top) / -c->dp + .5);
        if (y1 <= 0 || y0 >= h->h) continue;
        float side[2];
        dom_sizes(r, side);                     /* on the way there may be rows that won't be on screen */
        struct dom_row o = dom_row(side, g.dom_w);
        dom_paint(glide.axis, g.side_w, h->h, y0, y1, &o);
    }
}

static void dom_send(int y0, int y1) {
    size_t stride = (size_t)g.dom_w * 3;
    if (y1 > z.h.hb) y1 = z.h.hb;
    if (y0 < y1) term_image(&z.t, IMG_DOM, g.dom + y0 * stride, stride, g.dom_w, y1 - y0, 1, 0, y0);
}

/* Like the axis there's a picture of all the rows kept, so scrolling only moves it. A row is only
 * drawn when it's on screen and says something new. */
static void dom_draw(void) {
    struct heat *h = &z.h;
    struct term *t = &z.t;
    if (!g.dom_w || glide.on) return;
    dom_scale(z.font->h + 5);
    if (!g.dom_on) {
        rect(g.dom, g.dom_w, h->hb, 0, 0, g.dom_w, h->hb, AXIS_BG);
        term_image(t, IMG_DOM, g.dom, (size_t)g.dom_w * 3, g.dom_w, h->hb, 0, 0, 0);
        g.dom_on = 1;
        g.dom_view = -1;
        g.dom_top = NAN;
    }
    if (h->top != g.dom_top || h->dp != g.dom_dp) {     /* they're all somewhere else */
        for (int r = 0; r < h->hb; r++) g.dom_has[r].full = g.dom_has[r].bar[0] = -1;
        g.dom_top = h->top;
        g.dom_dp = h->dp;
    }
    int from = 0, to = 0;                       /* rows next to each other go together */
    for (int r = dom_first(h->view); r < dom.n && dom_top(r) < h->view + h->h; r++) {
        struct dom_row *has = &g.dom_has[r], was = *has;
        if (has->full == dom.full && !memcmp(has->side, dom.side[r], sizeof has->side)) continue;
        *has = dom_row(dom.side[r], g.dom_w);
        if (!memcmp(has->bar, was.bar, sizeof was.bar) && !strcmp(has->s, was.s)) continue;     /* too little to see */
        int y0 = dom_top(r), y1 = dom_top(r + 1);
        dom_paint(g.dom, g.dom_w, h->hb, y0, y1, has);
        if (y0 > to + dom.bands * h->px) dom_send(from, to), from = y0;
        to = y1;
    }
    dom_send(from, to);
    if (h->view == g.dom_view) return;
    term_place(t, IMG_DOM, 1, g.img_cols + 1, 1, 0, 0, 0, h->view, g.dom_w, h->h, Z_CHART);
    g.dom_view = h->view;
}

/* The same as text, a row of it every line. */
static void dom_cells(int col, int rows) {
    dom_scale(2);
    for (int y = 0, was = -1; y < rows; y++) {
        int r = dom_first(z.h.view + 2 * y + 1);
        if (r >= dom.n) break;
        struct dom_row o = dom_row(dom.side[r], z.dom_cols);
        int s = o.bar[ZQ_ASK] > o.bar[ZQ_BID] ? ZQ_ASK : ZQ_BID;
        char line[32];
        snprintf(line, sizeof line, "%*s ", z.dom_cols - 1, r == was ? "" : o.s);
        term_printf(&z.t, "\033[%d;%dH\033[38;2;160;168;180;48;2;%d;%d;%dm%.*s\033[48;2;%d;%d;%dm%s\033[0m", y + 1, col,
                    DOM[s][0], DOM[s][1], DOM[s][2], o.bar[s], line, AXIS_BG[0], AXIS_BG[1], AXIS_BG[2], line + o.bar[s]);
        was = r;
    }
}

static int tile_w(int w) { return w > 128 * TILES ? (w + TILES - 1) / TILES : 128; }

/* The part of the picture the camera sees, over the whole chart, what goes on it, and an axis
 * to match. */
static void glide_draw(void) {
    struct heat *h = &z.h;
    struct term *t = &z.t;
    struct cam c = glide.at;
    int use = pic_for(&c);
    const struct pic *p = &glide.pic[use];      /* there's always one: a glide starts with it */
    struct view v = view_of(p, &c);
    int x0 = v.l > 0 ? (int)lround(v.l) : 0, x1 = v.r < p->wide ? (int)lround(v.r) : p->wide;
    int y0 = v.u > 0 ? (int)lround(v.u) : 0, y1 = v.d < p->tall ? (int)lround(v.d) : p->tall;
    if (x1 > x0 && y1 > y0)
        term_stretch(t, IMG_PIC + use, 1, 1, 1, g.img_cols, h->h / t->cell_h, x0, y0, x1 - x0, y1 - y0, Z_GLIDE);
    if (glide.shown >= 0 && glide.shown != use) term_unplace(t, IMG_PIC + glide.shown, 1);
    glide.shown = use;
    marks_take(&glide.is, h);
    int tw = tile_w(h->w);
    for (int j = 0; j * tw < h->w; j++) {       /* each only as tall as what's in it */
        int n = h->w - j * tw < tw ? h->w - j * tw : tw, lo = h->h, hi = -1;
        size_t row = (size_t)n * 4;
        marks_draw(&p->marks, &glide.is, &c, h->w, h->h, j * tw, n, glide.tile, &lo, &hi);
        marks_draw(&glide.is, NULL, &c, h->w, h->h, j * tw, n, glide.tile, &lo, &hi);
        if (hi < lo) {
            if (g.tile[j]) term_forget(t, IMG_TILE + j);
            g.tile[j] = 0;
            continue;
        }
        term_image_rgba(t, IMG_TILE + j, glide.tile + lo * row, n, hi - lo + 1);
        term_place(t, IMG_TILE + j, 1, j * tw / t->cell_w + 1, lo / t->cell_h + 1, j * tw % t->cell_w, lo % t->cell_h,
                   0, 0, n, hi - lo + 1, Z_MARKS);
        g.tile[j] = 1;
        memset(glide.tile + lo * row, 0, (hi - lo + 1) * row);
    }
    rect(glide.axis, g.side_w, h->h, 0, 0, g.side_w, h->h, AXIS_BG);
    axis_labels(glide.axis, g.side_w, h->h, g.dom_w, c.top, c.dp, h->book.tick, z.precision, z.font);
    if (g.dom_w) dom_glide(&c);
    term_image(t, IMG_GLIDE_AXIS, glide.axis, (size_t)g.side_w * 3, g.side_w, h->h, 0, 0, 0);
    term_place(t, IMG_GLIDE_AXIS, 1, g.img_cols + 1, 1, 0, 0, 0, 0, g.side_w, h->h, Z_GLIDE);
    g.gliding = 1;
}

static void gfx_draw(int what, const struct span *changed) {
    struct heat *h = &z.h;
    struct term *t = &z.t;
    if (what >= 0) strips_draw(what, changed);
    if (glide.on) glide_draw();
    else if (g.gliding) {
        pics_forget(), term_forget(t, IMG_GLIDE_AXIS), tiles_forget();
        g.gliding = 0;
    }
    struct cam c = cam();

    /* the mid in a box: a tiny image of its own */
    double mid = heat_mid(h);
    char s[32] = "";
    int bh = box_height(z.font), y = INT_MIN + 1;
    if (!isnan(mid)) {
        snprintf(s, sizeof s, "%.*f", z.precision, mid);
        y = (int)floor((c.top - mid) / c.dp + 1e-6) - bh / 2;
    }
    if (strcmp(s, g.mid)) {
        if (*s) {
            mid_label(g.box, g.ax_w, bh, 0, bh / 2, s, z.font);
            term_image(t, IMG_MID, g.box, (size_t)g.ax_w * 3, g.ax_w, bh, 0, 0, 0);
        }
        strcpy(g.mid, s);
        g.mid_y = INT_MIN;
    }
    if (y != g.mid_y) {
        if (*s && y >= 0 && y + bh <= h->h)
            term_place(t, IMG_MID, 1, g.ax_col, y / t->cell_h + 1, 0, y % t->cell_h, 0, 0, g.ax_w, bh, Z_MID);
        else
            term_unplace(t, IMG_MID, 1);
        g.mid_y = y;
    }
}

/* The time axis, in its own row under the chart. Every label is a small image, so it's on its column
 * to the pixel and following now only moves them: just new ones get sent. */
static void time_draw(void) {
    struct term *t = &z.t;
    const struct font *f = z.font;
    struct cam c = cam();
    int w = z.h.w, h = t->cell_h, tick = h / 6, used[TIMES] = { 0 }, n = 0;
    struct { char s[16]; int64_t ts; int x, w, slot; } want[TIMES];
    double left = c.right - w * c.dt, half = 6.0 * f->w;        /* they come in from outside the edges */
    int64_t step = time_step(c.dt, f->w), ts = left > half * c.dt ? (int64_t)(left - half * c.dt) : 0;
    for (ts = time_first(ts, step); z.h.top && n < TIMES && (double)ts < c.right + half * c.dt; ts += step) {
        time_text(want[n].s, sizeof want[n].s, ts, step, 1);
        want[n].ts = ts;
        want[n].w = (int)strlen(want[n].s) * f->w + 2;
        want[n].x = (int)floor(((double)ts - left) / c.dt + 1e-6) - want[n].w / 2;
        want[n].slot = -1;
        for (int i = 0; i < TIMES; i++)
            if (g.time[i].ts == ts && !strcmp(g.time[i].s, want[n].s)) used[want[n].slot = i] = 1;
        n++;
    }
    for (int i = 0; i < TIMES; i++)
        if (g.time[i].s[0] && !used[i]) term_forget(t, IMG_TIME + i), g.time[i].s[0] = 0;
    for (int j = 0, i = 0; j < n; j++) {
        int iw = want[j].w, x = want[j].x;
        if (want[j].slot < 0) {
            while (g.time[i].s[0]) i++;
            uint8_t *px = malloc((size_t)iw * h * 3);
            if (!px) return;
            rect(px, iw, h, 0, 0, iw, h, AXIS_BG);
            rect(px, iw, h, iw / 2, 0, 1, tick, AXIS_FG);
            text(px, iw, h, 1, tick + (h - tick - f->h) / 2, want[j].s, strchr(want[j].s, '-') ? CUR_FG : AXIS_FG, f);
            term_image(t, IMG_TIME + i, px, (size_t)iw * 3, iw, h, 0, 0, 0);
            free(px);
            strcpy(g.time[i].s, want[j].s);
            g.time[i].ts = want[j].ts;
            g.time[i].x = INT_MIN;
            want[j].slot = i;
        }
        if (g.time[want[j].slot].x == x) continue;
        int from = x < 0 ? -x : 0, to = x + iw > w ? w - x : iw;        /* cut off at the edges */
        term_place(t, IMG_TIME + want[j].slot, 1, (x + from) / t->cell_w + 1, t->rows - 1, (x + from) % t->cell_w, 0, from, 0,
                   to - from, h, Z_TIME);
        g.time[want[j].slot].x = x;
    }
}

/* What time it is, in the corner between the axes. Replaying: what time it was. */
static void clock_text(char *s, size_t cap) { time_text(s, cap, z.sec * 1000 * MS, 1000 * MS, 0); }
static void clock_draw(void) {
    struct term *t = &z.t;
    const struct font *f = z.font;
    int w = g.ax_w, h = t->cell_h, tick = h / 6;
    char s[sizeof g.clock];
    clock_text(s, sizeof s);
    if (!strcmp(s, g.clock)) return;
    uint8_t *px = malloc((size_t)w * h * 3);
    if (!px) return;
    rect(px, w, h, 0, 0, w, h, AXIS_BG);
    text(px, w, h, tick_len(f) + 4, tick + (h - tick - f->h) / 2, s, CUR_FG, f);
    term_image(t, IMG_CLOCK, px, (size_t)w * 3, w, h, 0, 0, 0);
    term_place(t, IMG_CLOCK, 1, g.ax_col, t->rows - 1, 0, 0, 0, 0, w, h, Z_TIME);
    free(px);
    strcpy(g.clock, s);
}

/* no graphics: ▀ half blocks, the axes as text */
static void cells_draw(void) {
    struct term *t = &z.t;
    uint8_t *px = term_canvas(t, z.h.w, z.h.h);
    if (!px) return;
    paint(px, z.h.w, &z.h, z.h.comp);
    term_present_cells(t);
    if (!z.h.top) return;
    double mid = heat_mid(&z.h), top = z.h.top - z.h.view * z.h.dp, step = nice_step(z.h.dp, 6, z.h.book.tick);
    if (z.dom_cols) dom_cells(z.h.w + 1, z.h.h / 2);
    int img = z.h.w + z.dom_cols, d = decimals(step, z.precision), mid_row = isnan(mid) ? -1 : (int)((top - mid) / z.h.dp / 2);
    int rows = z.h.h / 2, w = z.h.w;
    int64_t every = time_step((double)z.h.dt, 1), left = (z.h.k - w + 1) * z.h.dt;
    char bg[32];                                /* ours: the terminal's own can be white */
    snprintf(bg, sizeof bg, "\033[0;48;2;%d;%d;%dm", AXIS_BG[0], AXIS_BG[1], AXIS_BG[2]);
    term_printf(t, "\033[%d;1H%s\033[38;2;125;133;145m\033[K", rows + 1, bg);
    for (int64_t ts = time_first(left, every); ts <= z.h.k * z.h.dt; ts += every) {
        char s[16];
        time_text(s, sizeof s, ts, every, 1);
        int n = (int)strlen(s), col = (int)((ts - left) / z.h.dt) - n / 2;
        if (col >= 0 && col + n <= w) term_printf(t, "\033[%d;%dH%s", rows + 1, col + 1, s);
    }
    char clock[16];
    clock_text(clock, sizeof clock);
    term_printf(t, "\033[%d;%dH\033[38;2;225;230;235m%s", rows + 1, img + 2, clock);
    for (int r = 0; r < rows; r++) term_printf(t, "\033[%d;%dH%s\033[K", r + 1, img + 1, bg);
    for (double p = floor(top / step) * step; (top - p) / z.h.dp < z.h.h && p > step / 2; p -= step)
        term_printf(t, "\033[%d;%dH\033[38;2;125;133;145m %.*f", (int)((top - p) / z.h.dp / 2) + 1, img + 1, d, p);
    if (!isnan(mid) && mid_row >= 0 && mid_row < rows)
        term_printf(t, "\033[%d;%dH\033[1;38;2;13;15;20;48;2;205;212;218m %.*f \033[0m", mid_row + 1, img + 1,
                    z.precision, mid);
}

/* ---- the mouse: a cross, its price and time on the axes, and a box that says what's there */

enum { AWAY, CHART, AXIS, TIME };

/* The column the mouse is on. */
static int64_t mouse_col(const struct cam *c) {
    return (int64_t)((c->right - (z.h.w - 1 - z.mx + .5) * c->dt) / (double)z.h.dt);
}

static double floor_tick(double p) { return floor(p / z.h.book.tick + 1e-6) * z.h.book.tick; }

/* What's at the mouse: price, time, liquidity, trades. How many lines. */
static int tip_lines(char s[4][48]) {
    struct heat *h = &z.h;
    struct cam c = cam();
    double price = c.top - (z.my + .5) * c.dp;
    int64_t k = mouse_col(&c);
    int row = (int)floor((h->top - price) / h->dp), side = 0, n = 0;
    if (k <= 0 || row < 0 || row >= h->hb) return 0;
    const struct dot *d = heat_dot_at(h, k, row);
    float size = heat_level_at(h, k, row, &side);
    snprintf(s[n++], 48, "%.*f", z.precision, floor_tick(price));
    time_text(s[n++], 48, k * h->dt, h->dt < 1000 * MS ? MS : 1000 * MS, 0);
    if (size > 0) snprintf(s[n++], 48, "%s %.4g", side == ZQ_BID ? "bid" : "ask", (double)size);
    if (d && d->buy > 0 && d->sell > 0) snprintf(s[n++], 48, "bought %.3g, sold %.3g", (double)d->buy, (double)d->sell);
    else if (d) snprintf(s[n++], 48, "%s %.3g", d->buy > 0 ? "bought" : "sold", (double)(d->buy + d->sell));
    return n;
}

/* Right of the mouse and below, or on the other side if there's no room. */
static int beside(int at, int gap, int size, int room) { return at + gap + size <= room ? at + gap : at - gap - size; }

/* A small image that follows the mouse to the pixel. It's only sent when what it says changes. */
static void tip_draw(void) {
    struct term *t = &z.t;
    char s[4][48] = { 0 };
    int n = z.over == CHART && z.h.top ? tip_lines(s) : 0, len = 0;
    for (int i = 0; i < n; i++)
        if ((int)strlen(s[i]) > len) len = (int)strlen(s[i]);
    if (!t->gfx) {                              /* half blocks: text, over what was just drawn */
        int col = beside(z.mx, 2, len + 2, z.h.w) + 1, row = beside(z.my / 2, 1, n, z.h.h / 2) + 1;
        for (int i = 0; i < n && col > 0 && row > 0; i++)
            term_printf(t, "\033[%d;%dH\033[48;2;24;28;37;38;2;%sm %-*s\033[0m", row + i, col,
                        i ? "160;168;180" : "225;230;235", len + 1, s[i]);
        return;
    }
    const struct font *f = z.font;
    int pad = f->w + 1, line = f->h + f->h * 2 / 3, w = len * f->w + 2 * pad, h = n * line - (line - f->h) + 2 * pad;
    int x = beside(z.mx, 2 * f->w, w, z.h.w), y = beside(z.my, 2 * f->w, h, z.h.h);
    if (!n || x < 0 || y < 0) {
        if (g.tip.n) term_unplace(t, IMG_TIP, 1);
        g.tip.n = 0;
        return;
    }
    if (n != g.tip.n || memcmp(s, g.tip.s, sizeof s)) {
        uint8_t *px = malloc((size_t)w * h * 3);
        if (!px) return;
        rect(px, w, h, 0, 0, w, h, CUR_BG);     /* a thin border */
        rect(px, w, h, 1, 1, w - 2, h - 2, TIP_BG);
        for (int i = 0; i < n; i++) text(px, w, h, pad, pad + i * line, s[i], i ? TIP_FG : CUR_FG, f);
        term_image(t, IMG_TIP, px, (size_t)w * 3, w, h, 0, 0, 0);
        free(px);
        memcpy(g.tip.s, s, sizeof s);
        g.tip.n = n;
        g.tip.x = -1;
    }
    if (x == g.tip.x && y == g.tip.y) return;
    term_place(t, IMG_TIP, 1, x / t->cell_w + 1, y / t->cell_h + 1, x % t->cell_w, y % t->cell_h, 0, 0, w, h, Z_TIP);
    g.tip.x = x;
    g.tip.y = y;
}

/* ---- the keys, in a window in the middle. Text, so it's over every image */

static void help_draw(void) {
    static const char *const keys[][2] = {
        { "drag, arrows", "pan" },
        { "scroll, + -", "zoom time" },
        { "ctrl+scroll, [ ]", "zoom price" },
        { "scroll on an axis", "zoom only that" },
        { "f", "back to now, fit the price" },
        { "c, shift+c", "more, less contrast" },
        { "d", "ladder (DOM)" },
        { "space", "pause" },
        { ", .", "slower, faster" },
        { "k", "close this" },
        { "q", "quit" },
    };
    struct term *t = &z.t;
    int skip = z.replay ? 0 : 2;                /* space , . are only for replays */
    int n = (int)(sizeof keys / sizeof *keys) - skip, w = 2 + 18 + 3 + 26 + 4;
    int col = (t->cols - w) / 2 + 1, row = (t->rows - 2 - n - 4) / 2 + 1;
    if (t->gfx && z.help == z.help_on) return;  /* it stays, and nothing's drawn over it */
    if (col < 1) col = 1;
    if (row < 1) row = 1;
    for (int i = 0; i < n + 4 && row + i < t->rows - 1 && (z.help || z.help_on); i++) {
        const char *edge = "\033[48;2;24;28;37;38;2;62;70;86m";
        term_printf(t, "\033[%d;%dH", row + i, col);
        if (!z.help) term_printf(t, "\033[0m%*s", w, "");       /* the chart's under it */
        else if (!i || i == n + 3) {
            term_printf(t, "%s%s", edge, i ? "\u2570" : "\u256d\u2500 \033[38;2;225;230;235mkeybinds\033[38;2;62;70;86m ");
            for (int c = i ? 0 : 11; c < w - 2; c++) term_printf(t, "\u2500");
            term_printf(t, "%s\033[0m", i ? "\u256f" : "\u256e");
        } else {
            const char *const *k = i > 1 && i < n + 2 ? keys[i - 2 < 7 ? i - 2 : i - 2 + skip] : (const char *const[2]){ "", "" };
            term_printf(t, "%s\u2502  \033[38;2;225;230;235m%-18s   \033[38;2;160;168;180m%-26s  %s\u2502\033[0m", edge, k[0],
                        k[1], edge);
        }
    }
    z.help_on = z.help;
}

/* The time at the mouse, in a box on the time axis. */
static void cross_time(int x) {
    struct term *t = &z.t;
    const struct font *f = z.font;
    struct cam c = cam();
    char s[sizeof g.cur_time];
    int64_t k = x < 0 ? 0 : mouse_col(&c);
    if (k <= 0) {
        if (g.cur_x >= 0) term_unplace(t, IMG_CUR_TIME, 1);
        g.cur_x = -1;
        return;
    }
    time_text(s, sizeof s, k * z.h.dt, z.h.dt < 1000 * MS ? MS : 1000 * MS, 0);
    int h = t->cell_h, w = (int)strlen(s) * f->w + 2 * (f->w + 1), at = x - w / 2;
    at = at < 0 ? 0 : at > z.h.w - w ? z.h.w - w : at;
    if (at < 0) return;
    if (strcmp(s, g.cur_time)) {
        uint8_t *px = malloc((size_t)w * h * 3);
        if (!px) return;
        rect(px, w, h, 0, 0, w, h, CUR_BG);
        text(px, w, h, f->w + 1, h / 6 + (h - h / 6 - f->h) / 2, s, CUR_FG, f);
        term_image(t, IMG_CUR_TIME, px, (size_t)w * 3, w, h, 0, 0, 0);
        free(px);
        strcpy(g.cur_time, s);
        g.cur_x = -1;
    }
    if (at == g.cur_x) return;
    term_place(t, IMG_CUR_TIME, 1, at / t->cell_w + 1, t->rows - 1, at % t->cell_w, 0, 0, 0, w, h, Z_CUR_TIME);
    g.cur_x = at;
}

static void cross_draw(void) {
    struct term *t = &z.t;
    int w = z.h.w, h = z.h.h, x = z.over == CHART || z.over == TIME ? z.mx : -1, y = z.over == CHART || z.over == AXIS ? z.my : -1;
    cross_time(x);
    w += g.dom_w;                               /* over the ladder too */
    if (z.over && !g.lines) {
        int most = w > h ? w : h;
        uint8_t *px = malloc((size_t)most * 3);
        if (!px) return;
        rect(px, most, 1, 0, 0, most, 1, CROSS);
        term_image(t, IMG_ACROSS, px, (size_t)w * 3, w, 1, 0, 0, 0);
        term_image(t, IMG_DOWN, px, 3, 1, h, 0, 0, 0);
        free(px);
        g.lines = 1;
    }
    if (x != g.mx) {
        if (x < 0) term_unplace(t, IMG_DOWN, 1);
        else term_place(t, IMG_DOWN, 1, x / t->cell_w + 1, 1, x % t->cell_w, 0, 0, 0, 1, h, Z_CROSS);
        g.mx = x;
    }
    if (y != g.my) {
        if (y < 0) term_unplace(t, IMG_ACROSS, 1), term_unplace(t, IMG_CUR, 1), g.cur_y = -1;
        else term_place(t, IMG_ACROSS, 1, 1, y / t->cell_h + 1, 0, y % t->cell_h, 0, 0, w, 1, Z_CROSS);
        g.my = y;
    }
    if (y < 0) return;
    struct cam c = cam();
    char s[sizeof g.cur];
    int bh = z.font->h + 6, top = y - bh / 2;
    top = top < 0 ? 0 : top > h - bh ? h - bh : top;
    snprintf(s, sizeof s, "%.*f", z.precision, floor_tick(c.top - (y + .5) * c.dp));
    if (strcmp(s, g.cur)) {
        rect(g.box, g.ax_w, bh, 0, 0, g.ax_w, bh, CUR_BG);
        text(g.box, g.ax_w, bh, tick_len(z.font) + 4, 3, s, CUR_FG, z.font);
        term_image(t, IMG_CUR, g.box, (size_t)g.ax_w * 3, g.ax_w, bh, 0, 0, 0);
        strcpy(g.cur, s);
        g.cur_y = -1;
    }
    if (top == g.cur_y) return;
    term_place(t, IMG_CUR, 1, g.ax_col, top / t->cell_h + 1, 0, top % t->cell_h, 0, 0, g.ax_w, bh, Z_CUR);
    g.cur_y = top;
}

static void layout(void) {
    struct term *t = &z.t;
    term_size(t);
    z.font = &FONTS[t->cell_h >= 34];
    char probe[64];
    double mid = heat_mid(&z.h), at = z.h.top && !isnan(mid) ? z.h.top - (z.vt + z.h.h / 2.0) * z.h.dp : mid;
    int digits = snprintf(probe, sizeof probe, "%.*f", z.precision, isnan(mid) ? 100000.0 : mid);
    if (digits < 8) digits = 8;                 /* the clock's under it */
    z.axis_cols = t->gfx ? (axis_width(z.font, digits) + t->cell_w - 1) / t->cell_w : digits + 2;
    int cols = t->cols - z.axis_cols, rows = t->rows - 2;       /* the time axis and the status bar */
    z.dom_cols = !z.dom ? 0 : t->gfx ? (16 * z.font->w + t->cell_w - 1) / t->cell_w : 10;
    if (cols - z.dom_cols < 20) z.dom_cols = 0;
    cols -= z.dom_cols;
    if (cols < 4) cols = 4;
    if (rows < 2) rows = 2;
    z.h.min_px = !t->gfx ? 2 : t->cell_h >= 34 ? 10 : 5;
    heat_resize(&z.h, t->gfx ? cols * t->cell_w : cols, t->gfx ? rows * t->cell_h : rows * 2);
    dom.side = realloc(dom.side, (size_t)z.h.hb * sizeof *dom.side);
    z.h.dot = t->gfx ? t->cell_h / 5.f : .7f;
    if (t->gfx) {
        gfx_forget_all();
        g.img_cols = cols;
        g.ax_w = z.axis_cols * t->cell_w;
        g.ax_col = cols + z.dom_cols + 1;
        g.dom_w = z.dom_cols * t->cell_w;
        g.side_w = g.dom_w + g.ax_w;
        g.dom = realloc(g.dom, (size_t)g.dom_w * z.h.hb * 3 + 1);
        g.dom_has = realloc(g.dom_has, (size_t)z.h.hb * sizeof *g.dom_has);
        g.axis = realloc(g.axis, (size_t)g.ax_w * z.h.hb * 3);
        g.box = realloc(g.box, (size_t)g.ax_w * box_height(z.font) * 3);
        glide.px = realloc(glide.px, (size_t)(z.h.w + z.h.w / 4) * (z.h.h + z.h.h / 2) * 3);
        glide.axis = realloc(glide.axis, (size_t)g.side_w * z.h.h * 3);
        free(glide.tile);
        glide.tile = calloc((size_t)tile_w(z.h.w) * z.h.h, 4);
        g.axis_top = NAN;
        g.mid[0] = 0;
        g.mid_y = INT_MIN;
    }
    term_printf(t, "\033[0m\033[2J");
    if (t->gfx) term_printf(t, "\033[%d;1H\033[48;2;%d;%d;%dm\033[K\033[0m", t->rows - 1, AXIS_BG[0], AXIS_BG[1], AXIS_BG[2]);
    z.bar[0] = 0;
    z.help_on = 0;
    center(isnan(mid) ? 0 : at);
    if (isnan(mid)) z.h.top = 0;
    else z.vt = z.h.view = (int)lround((z.h.top - at) / z.h.dp - z.h.h / 2.0);  /* the middle stays the middle */
}

#define SEP "\033[38;2;60;66;78m \u2502 \033[38;2;140;148;160m"

/* How wide text is on screen, without its escape codes. */
static int cells(const char *s) {
    int n = 0, esc = 0;
    for (; *s; s++) {
        if (*s == '\033') esc = 1;
        n += !esc && (*s & 0xc0) != 0x80;
        if (*s == 'm') esc = 0;
    }
    return n;
}

/* Written only when it changes. The numbers in it change 4 times a second. */
static void status(struct term *t) {
    int64_t n0 = now(CLOCK_MONOTONIC);
    if (n0 - z.stats_at > 250 * MS || !z.stats[0]) {
        char a[16], b[16], c[16], d[16], col[32], where[64] = "", feed[48] = "live";
        int64_t since = now(CLOCK_REALTIME) - z.last_arrival;
        if (z.last_arrival && since > STALE)
            snprintf(feed, sizeof feed, "no data for %s", fmt_dur(since / (1000 * MS) * (1000 * MS), col));
        const char *sep = SEP;
        double frame = win_p50(&z.frame_w);
        char fps[24] = "";                      /* as many as zc could draw: the terminal and the screen can't */
        if (frame > 0) snprintf(fps, sizeof fps, frame < 1e6 ? " (%.1fk fps)" : " (%.0f fps)", (frame < 1e6 ? 1e6 : 1e9) / frame);
        fmt_dur(z.h.dt, col);
        if (!z.live) {
            char back[32];
            int64_t now_col = z.h.dt ? (z.replay ? z.vnow : z.last_ts) / z.h.dt : 0;
            snprintf(where, sizeof where, ", back %s", fmt_dur((now_col - z.end) * z.h.dt, back));
        }
        if (z.fit) strcat(where, ", fit");
        if (z.contrast) snprintf(where + strlen(where), sizeof where - strlen(where), ", contrast %+d", z.contrast);
        /* the colours, and how much a band holds at the busy end */
        char key[512] = SEP;
        for (int i = 0; i < 16; i++) {          /* a heavy line: the terminal draws it, no gaps */
            uint8_t c3[3];
            heat_palette(i / 15.f, c3);
            snprintf(key + strlen(key), sizeof key - strlen(key), "\033[38;2;%d;%d;%dm\u2501", c3[0], c3[1], c3[2]);
        }
        snprintf(key + strlen(key), sizeof key - strlen(key), "\033[38;2;140;148;160m %.3g%s%s", z.h.ref, *z.base ? " " : "", z.base);
        if (!z.h.top)
            snprintf(z.stats, sizeof z.stats, "waiting for the book");
        else if (z.replay)
            snprintf(z.stats, sizeof z.stats, "replay %gx%s%s%s%s%s a column%sframe %s%s, worst %s", z.speed,
                     z.paused ? (z.upto == z.tape.n ? ", end" : ", paused") : "", where, key, sep, col, sep, fmt_ns(frame, c), fps,
                     fmt_ns(win_max(&z.frame_w), d));
        else {
            char lag[160] = "";               /* only once something came in live */
            if (z.exch_w.n) snprintf(lag, sizeof lag, "%sexchange to screen %s%srelay to screen %s", sep,
                                     fmt_ns(win_p50(&z.exch_w), a), sep, fmt_ns(win_p50(&z.screen_w), b));
            snprintf(z.stats, sizeof z.stats, "%s%s%s%s%s%s a column%sframe %s%s, worst %s", feed, where, key, lag, sep, col, sep,
                     fmt_ns(frame, c), fps, fmt_ns(win_max(&z.frame_w), d));
        }
        z.stats_at = n0;
    }
    /* Too narrow for all of it: the last numbers go, one at a time, not half of one. */
    const char *end = z.note[0] ? z.note : "\033[38;2;225;230;235mk\033[38;2;140;148;160m  keybinds";
    char stats[sizeof z.stats];
    strcpy(stats, z.stats);
    while (1 + cells(z.name) + 3 + cells(stats) + 3 + cells(end) + 1 > t->cols) {
        char *cut = NULL;
        for (char *p = stats; (p = strstr(p, SEP)); p++) cut = p;
        if (!cut) break;
        *cut = 0;
    }
    char s[sizeof z.bar];
    snprintf(s, sizeof s, "\033[%d;1H\033[48;2;17;20;27m\033[K \033[1;38;2;225;230;235m%s\033[22m" SEP "%s" SEP "%s\033[0m",
             t->rows, z.name, stats, end);
    if (!strcmp(s, z.bar)) return;
    strcpy(z.bar, s);
    term_printf(t, "%s", s);
}

/* No book yet, or ever: a coin that isn't traded any more has none. Say so, unless zc just started. */
static void draw_nothing(int64_t t) {
    if (!z.dirty || t - z.started < 500 * MS) return;
    status(&z.t);
    term_flush(&z.t);
    z.dirty = 0;
}

static void draw(void) {
    int64_t t0 = now(CLOCK_MONOTONIC);
    struct term *t = &z.t;
    struct span changed[2];
    if (glide.on) glide_move();
    /* Early in a glide the chart under it can wait: another zoom might be right behind. */
    int what = glide.on && t0 - glide.t0 < GLIDE / 3 ? -1 : heat_compose(&z.h, changed);
    term_printf(t, "\033[?2026h");          /* the terminal shows it all at once */
    if (t->gfx) gfx_draw(what, changed), dom_draw(), time_draw(), clock_draw(), cross_draw();
    else cells_draw();
    tip_draw();
    help_draw();
    status(t);
    term_printf(t, "\033[?2026l");
    term_flush(t);

    int64_t t1 = now(CLOCK_MONOTONIC);
    win_add(&z.frame_w, (double)(t1 - z.began));
    if (z.pending_recv && !glide.on) {      /* a glide covers what's new */
        int64_t wall = now(CLOCK_REALTIME);
        win_add(&z.screen_w, (double)(wall - z.pending_recv));
        win_add(&z.exch_w, (double)(wall - z.pending_exch));
        z.pending_recv = 0;
    }
    z.drawn_at = t0;
    z.dirty = glide.on;
    seen.top = z.h.top, seen.dp = z.h.dp, seen.dt = z.h.dt, seen.view = z.h.view, seen.cam = cam_heat();
}

/* ---- keys */

enum { UP, DOWN, RIGHT, LEFT };                 /* in the order of their escape codes, A to D */
#define ARROW 0x110000                          /* past the last codepoint */
#define TAP 0.125                               /* a tap moves 1/8 of the screen */
#define SPEED 0.8                               /* at 0.8 screens a second. Holding keeps going */

static void history(void) {                     /* stop following now */
    if (z.live) z.live = 0, z.et = (double)z.end;
}

/* One step of zoom. Column x, or row y, stays where it is. */
static void zoom_time(int out, double x) {
    int64_t dt = dt_step(z.h.dt, out);
    double off = z.h.w - 1 - x;
    if (dt == z.h.dt) return;
    if (!z.live) z.et = (z.et - off + .5) * (double)z.h.dt / (double)dt + off - .5, z.end = llround(z.et);
    z.h.dt = dt;                                /* following now: the right edge stays on it */
    z.rebuild = z.by_hand = 1;
}

static void zoom_price(int out, double y) {
    double price = z.h.top - (z.h.view + y) * z.h.dp, dp = dp_step(z.h.dp, out);
    if (dp == z.h.dp || (out && dp * z.h.h > 4 * heat_mid(&z.h))) return;     /* that's all of the book */
    heat_zoom(&z.h, dp);
    z.fit = 0;
    center(price);
    z.h.view = (int)lround((z.h.top - price) / dp - y);
    z.vt = z.h.view;
    z.by_hand = 1;
}

static void press(int key, int ev) {
    int64_t t = now(CLOCK_MONOTONIC);
    z.dirty = 1;
    if (key >= ARROW) {
        int a = key - ARROW;
        int64_t last = z.held_seen[a];
        if (ev == 3) { z.held[a] = 0; return; }
        z.held_seen[a] = t;
        if (ev == 2 && z.t.kbd) return;         /* held: it's moving already */
        if (!z.t.kbd && t - last < 200 * MS) {  /* no kitty keys: a quick repeat means held */
            z.held[a] = 1;
            return;
        }
        z.owed[a] += TAP;
        z.held[a] = z.t.kbd;
        return;
    }
    if (ev == 3) return;
    if (key == 'q' || key == 3) quit = 1;
    else if (key == '+' || key == '=' || key == '-') zoom_time(key == '-', z.h.w - .5);     /* around the right edge */
    else if (key == ']' || key == '[') zoom_price(key == '[', z.h.h / 2.0);                 /* and the middle */
    else if (key == 'f') {
        z.fit = z.live = z.refit = z.by_hand = 1;
    } else if (key == 'c' || key == 'C') {
        int to = z.contrast + (key == 'c' ? 1 : -1);
        if (to < -4 || to > 8) return;          /* all bright, or hardly anything left */
        heat_contrast(&z.h, z.contrast = to);
    } else if (key == 'd') {
        z.dom = !z.dom;
        resized = 1;
    } else if (key == 'k' || (key == 27 && z.help)) z.help = !z.help;
    else if (key == ' ' && z.replay) z.paused = !z.paused;
    else if (key == '.' && z.replay) z.speed *= 2;
    else if (key == ',' && z.replay) z.speed /= 2;
    else return;
    z.stats[0] = 0;
    z.dirty = 1;
}

/* Following now, or with the price fitted, a drag has to go a little further before it lets go
 * of that, so a small slip doesn't. How far to move. */
static double slack(double *moved, double by, double most) {
    *moved += by;
    if (fabs(*moved) <= most) return 0;
    by = *moved - copysign(most, *moved);
    *moved = 0;
    return by;
}

/* The chart moves with the mouse, right away: no gliding. */
static void drag(double dx, double dy) {
    if (z.live && dx < 0) z.drag_x = 0;         /* there's nothing after now */
    else if (z.live) dx = slack(&z.drag_x, dx, z.t.gfx ? z.t.cell_w * 2 : 2);
    if (dx > 0) history();
    if (!z.live) z.et -= dx, z.end = llround(z.et);
    if (z.fit) dy = slack(&z.drag_y, dy, z.t.gfx ? z.t.cell_h : 2);
    if (!dy) return;
    z.fit = 0;
    z.vt -= dy;
    long v = lround(z.vt);
    if (v >= 0 && v <= z.h.hb - z.h.h) z.h.view = (int)v;
}

/* b is the button and what else is down, the way xterm sends it. x, y count from 1. */
static void mouse(int b, int x, int y, int down) {
    struct term *t = &z.t;
    if (!z.h.w || !z.h.top) return;
    z.dirty = 1;
    if (b & 256) { z.over = AWAY; return; }     /* kitty: it left the window */
    int was_x = z.mx, was_y = z.my, axis = t->gfx ? g.side_w : z.dom_cols + z.axis_cols;
    x--, y--;
    if (t->mouse_px && !t->gfx) x /= t->cell_w, y /= t->cell_h;
    if (!t->mouse_px && t->gfx) x = x * t->cell_w + t->cell_w / 2, y = y * t->cell_h + t->cell_h / 2;
    z.mx = x;
    z.my = t->gfx ? y : y * 2;
    int row = t->gfx ? t->cell_h : 2;           /* the time axis is one tall */
    z.over = x < 0 || z.my < 0 || z.my >= z.h.h + row || x >= z.h.w + axis ? AWAY
           : z.my >= z.h.h ? x < z.h.w ? TIME : AWAY : x < z.h.w ? CHART : AXIS;
    if (b & 64) {                               /* scroll: 0 up, 1 down, 2 left, 3 right */
        if (!z.over) return;
        if (b & 2) {
            if (!(b & 1)) history();
            if (!z.live) z.et += (b & 1 ? 1 : -1) * z.h.w * TAP / 2;
        } else if (z.over == AXIS || (z.over == CHART && b & 16)) {     /* on its axis or with ctrl: price */
            zoom_price(b & 1, z.my + .5);
        } else {
            zoom_time(b & 1, x);
        }
        z.stats[0] = 0;
    } else if (b & 32) {                        /* moved, and 3 is no button */
        if ((b & 3) == 3) z.drag = 0;
        if (z.drag) drag(z.mx - was_x, z.my - was_y);
    } else if (!(b & 3)) {
        z.drag = down && z.over == CHART;
        z.drag_x = z.drag_y = 0;
    }
}

/* Keys come as text, or as escape codes: "\033[A" for an arrow, and with kitty's keyboard
 * protocol "\033[1;1:3A" (modifiers 1, event 3: released) or "\033[99;5u" (ctrl+c). The mouse
 * is "\033[<0;12;34M", with an m when a button's let go. How much of it was whole. */
static size_t keys(const char *k, size_t n) {
    for (size_t i = 0; i < n;) {
        int key, mods = 1, ev = 1;
        if (n - i > 2 && !memcmp(k + i, "\033[<", 3)) {
            int v[3] = { 0 }, neg[3] = { 0 }, f = 0;
            size_t j = i + 3;
            for (; j < n && ((k[j] >= '0' && k[j] <= '9') || k[j] == ';' || k[j] == '-'); j++) {
                if (k[j] == ';') f++;
                else if (f < 3 && k[j] == '-') neg[f] = 1;
                else if (f < 3 && v[f] < 100000) v[f] = v[f] * 10 + k[j] - '0';
            }
            if (j >= n) return i;
            i = j + 1;
            if (k[j] == 'M' || k[j] == 'm') mouse(v[0], neg[1] ? -v[1] : v[1], neg[2] ? -v[2] : v[2], k[j] == 'M');
            continue;
        }
        if (k[i] == '\033' && i + 1 < n && k[i + 1] == '[') {
            int v[2][2] = { { -1, -1 }, { -1, -1 } }, f = 0, s = 0;
            size_t j = i + 2;
            for (; j < n && ((k[j] >= '0' && k[j] <= '9') || k[j] == ';' || k[j] == ':'); j++) {
                if (k[j] == ';') f++, s = 0;
                else if (k[j] == ':') s++;
                else if (f < 2 && s < 2) v[f][s] = (v[f][s] < 0 ? 0 : v[f][s] * 10) + k[j] - '0';
            }
            if (j >= n) return i;
            i = j + 1;
            if (v[1][0] > 0) mods = v[1][0];
            if (v[1][1] > 0) ev = v[1][1];
            if (k[j] >= 'A' && k[j] <= 'D') key = ARROW + k[j] - 'A';
            else if (k[j] == 'u' && v[0][0] > 0) key = v[0][0];
            else continue;
            if ((mods - 1) & 4 && key == 'c') key = 3;
            else if ((mods - 1) & 1 && key == 'c') key = 'C';
        } else {
            key = (unsigned char)k[i++];
        }
        press(key, ev);
    }
    return n;
}

static void read_keys(void) {
    static char k[4096];                        /* a fast mouse sends a lot */
    static size_t had;                          /* half an escape code: the rest comes next */
    ssize_t n = read(0, k + had, sizeof k - had);
    if (n <= 0) return;
    size_t all = had + (size_t)n, used = keys(k, all);
    had = all - used < 64 ? all - used : 0;
    memmove(k, k + used, had);
}

/* Where the view should be, a frame at a time. An arrow moves it from the first frame, always at
 * the same speed: 1/8 of the screen for a tap, and for as long as it's held. */
static void navigate(double secs, int64_t now_col) {
    int64_t t = now(CLOCK_MONOTONIC);
    if (secs > 0.03) secs = 0.03;               /* it was asleep: this is the first frame */
    for (int a = 0; a < 4; a++) {
        if (t - z.held_seen[a] > (z.t.kbd ? 1200 : 150) * MS) z.held[a] = 0;       /* let go */
        if (!z.held[a] && z.owed[a] <= 0) continue;
        double by = SPEED * secs * (z.owed[a] > TAP ? z.owed[a] / TAP : 1);     /* many taps: faster */
        if (!z.held[a] && by > z.owed[a]) by = z.owed[a];
        z.owed[a] = z.owed[a] > by ? z.owed[a] - by : 0;
        if (a == UP || a == DOWN) {
            z.vt += (a == UP ? -1 : 1) * z.h.h * by;
            z.fit = 0;
        } else {
            if (a == LEFT) history();
            if (!z.live) z.et += (a == LEFT ? -1 : 1) * z.h.w * by;
        }
    }
    if (!z.live) {
        double first = z.tape.n ? (double)(z.tape.ev[0].ts / z.h.dt) + z.h.w / 4.0 : 0;
        if (z.et < first) z.et = first;         /* not past where the data starts */
        if (z.et >= (double)now_col) z.live = 1;
    }
    if (z.live) {
        z.end = now_col;
        z.et = (double)now_col;
    } else {
        int64_t d = llround(z.et) - z.end;
        if (d) z.end += d / 4 ? d / 4 : d > 0 ? 1 : -1;
    }
}

/* Up and down: slide within the rows kept, redraw from scratch when it runs off them. */
static void scroll(void) {
    if (z.fit) fit(z.refit);
    z.refit = 0;
    if (z.rebuild) return;
    int target = (int)lround(z.vt);
    if (target < 0 || target > z.h.hb - z.h.h) {
        double top = z.h.top - z.h.view * z.h.dp;
        center(z.h.top - (z.vt + z.h.h / 2.0) * z.h.dp);
        long v = lround((z.h.top - top) / z.h.dp);      /* it glides on from where it was */
        if (v >= 0 && v <= z.h.hb - z.h.h) z.h.view = (int)v;
        return;
    }
    int d = target - z.h.view;
    if (!d) return;
    z.h.view += d / 6 ? d / 6 : d > 0 ? 1 : -1;
    z.dirty = 1;
}

/* ---- one frame to a file, no terminal: for tests and benchmarks */

static int ppm(const char *out, int w, int h, double at) {
    int64_t end = z.tape.n ? z.tape.ev[0].ts + (int64_t)(at * 1e9) : 0;
    size_t upto = 0;
    while (upto < z.tape.n && (at <= 0 || z.tape.ev[upto].ts <= end)) upto++;
    z.font = &FONTS[0];
    heat_resize(&z.h, w, h);
    z.h.dot = h / 180.f;
    int64_t last = 0;
    for (size_t i = 0; i < upto; i++)
        if (z.tape.ev[i].ts > last) last = z.tape.ev[i].ts;
    int64_t right = last / z.h.dt;
    heat_goto(&z.h, &z.tape, upto, right);
    double mid = heat_mid(&z.h);
    if (isnan(mid)) { fprintf(stderr, "zc: no book at that point\n"); return 1; }
    double lo = mid, hi = mid;              /* frame where it traded, with some room */
    for (size_t i = 0; i < z.h.ndots; i++)
        if (z.h.dots[i].col > z.h.k - w) {
            if (z.h.dots[i].price < lo) lo = z.h.dots[i].price;
            if (z.h.dots[i].price > hi) hi = z.h.dots[i].price;
        }
    heat_zoom(&z.h, fmax((hi - lo) / 0.8 / h, z.h.book.tick));
    heat_center(&z.h, (lo + hi) / 2);
    int64_t t0 = now(CLOCK_MONOTONIC);
    heat_rebuild(&z.h, &z.tape, upto, right);
    int64_t t1 = now(CLOCK_MONOTONIC);
    struct span s2[2];
    int64_t t2 = now(CLOCK_MONOTONIC);
    heat_compose(&z.h, s2);
    int64_t t3 = now(CLOCK_MONOTONIC);
    char s[32];
    snprintf(s, sizeof s, "%.*f", z.precision, heat_mid(&z.h));
    int cw = w + axis_width(z.font, (int)strlen(s));
    uint8_t *px = malloc((size_t)cw * h * 3);
    double top = z.h.top - z.h.view * z.h.dp;
    paint(px, cw, &z.h, z.h.comp);
    rect(px, cw, h, w, 0, cw - w, h, AXIS_BG);
    axis_labels(px, cw, h, w, top, z.h.dp, z.h.book.tick, z.precision, z.font);
    mid_label(px, cw, h, w, (int)((top - heat_mid(&z.h)) / z.h.dp), s, z.font);
    FILE *f = fopen(out, "wb");
    if (!f) return 1;
    fprintf(f, "P6\n%d %d\n255\n", cw, h);
    fwrite(px, 3, (size_t)cw * h, f);
    fclose(f);
    printf("zc: %zu events, rebuild %.2f ms, drawing every column %.2f ms (%dx%d, %d rows kept)\n", upto,
           (double)(t1 - t0) / 1e6, (double)(t3 - t2) / 1e6, cw, h, z.h.hb);
    free(px);
    return 0;
}

static void usage(FILE *f) {
    fprintf(f, "usage: zc [-h host] [-p port] [symbol]   live from zqd (default binance:BTCUSDT on 127.0.0.1)\n"
               "       zc [-a secs] file.zq              replay a recording\n"
               "       zc -P out.ppm [-g WxH] [-a secs] [-d ms] file.zq   one frame to a file\n"
               "  -a s    start this many seconds in (default: the start, or the end for -P)\n"
               "  -d ms   time per column (default 100)\n"
               "  -r x    replay speed (default 1)\n"
               "  -h, -V  on their own: this help, the version\n"
               "keys:  q quit, arrows pan (hold to keep going), + - time zoom, [ ] price zoom,\n"
               "       f back to now and fit the price, c shift+c more/less contrast,\n"
               "       d the ladder (DOM) on/off,\n"
               "       space pause, , . slower/faster (replay), k all of these on screen\n"
               "mouse: drag to pan, scroll to zoom time, ctrl+scroll or scroll on its axis for price\n");
}

int main(int argc, char **argv) {
    const char *out = NULL;
    int w = 1600, h = 900, opt;
    double at = 0;
    z.host = "127.0.0.1";
    z.port = ZQ_PORT;
    z.fd = -1;
    if (argc == 2 && !strcmp(argv[1], "-h")) { usage(stdout); return 0; }      /* no host: they want help */
    while ((opt = getopt(argc, argv, "h:p:P:g:a:d:r:vV")) != -1) {
        switch (opt) {
        case 'h': z.host = optarg; break;
        case 'p': z.port = optarg; break;
        case 'P': out = optarg; break;
        case 'g': sscanf(optarg, "%dx%d", &w, &h); break;
        case 'a': at = atof(optarg); break;
        case 'd': z.dt = (int64_t)(atof(optarg) * MS); break;
        case 'r': z.speed = atof(optarg); break;
        case 'v': case 'V': puts("zc " ZEROCHART_VERSION); return 0;
        default: usage(stderr); return 2;
        }
    }
    const char *arg = optind < argc ? argv[optind] : NULL;
    z.live = z.fit = 1;
    if (z.speed <= 0) z.speed = 1;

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
    z.wall = z.started = now(CLOCK_MONOTONIC);
    if (z.replay && z.tape.n) z.vnow = z.tape.ev[0].ts + (int64_t)(at * 1e9);

    int64_t ran = 0;
    while (!quit) {
        int64_t t = now(CLOCK_MONOTONIC);
        int moving = !z.loading && (z.dirty || z.h.view != lround(z.vt) || z.end != llround(z.et) || z.held[0] ||
                                    z.held[1] || z.held[2] || z.held[3] || z.owed[0] > 0 || z.owed[1] > 0 ||
                                    z.owed[2] > 0 || z.owed[3] > 0 || (z.replay ? !z.paused : z.synced));
        /* The next frame starts FRAME after the last one did, or as soon as something comes in after that. */
        int64_t due = z.drawn_at + FRAME, look = ran + FRAME, wait = z.dirty || look < due ? due - t : look - t;
        if (!moving) wait = 250 * MS;
        if (wait < 0) wait = 0;
        struct pollfd p[2] = { { 0, POLLIN, 0 }, { z.fd, POLLIN, 0 } };
        int woke = ppoll(p, z.fd >= 0 ? 2 : 1, &(struct timespec){ 0, wait < 250 * MS ? wait : 250 * MS }, NULL) > 0;
        if (woke && p[0].revents & POLLIN) read_keys();
        if (woke && z.fd >= 0 && p[1].revents) live_read();
        t = now(CLOCK_MONOTONIC);
        if (!z.replay && z.fd < 0 && t >= z.retry_at && (z.fd = dial()) < 0) z.retry_at = t + 1000 * MS;
        if (!z.ready || z.loading) continue;
        if (t < due || (!woke && t < look)) continue;
        ran = z.began = t;
        trim();
        if (resized) { resized = 0; layout(); z.dirty = 1; }

        /* the clock: replay's own, or live's newest event plus however long ago it came */
        int64_t clock;
        if (z.replay) {
            if (!z.paused) z.vnow += (int64_t)((t - z.wall) * z.speed);
            z.wall = t;
            while (z.upto < z.tape.n && z.tape.ev[z.upto].ts <= z.vnow) z.upto++;
            if (z.upto == z.tape.n) {           /* the end: stay there, nothing comes after it */
                z.paused = 1;
                if (z.upto && z.vnow > z.tape.ev[z.upto - 1].ts) z.vnow = z.tape.ev[z.upto - 1].ts;
            }
            clock = z.vnow;
        } else {
            z.upto = z.tape.n;
            clock = clock_live(t, t - z.nav_at);
            /* a relay with nothing to say still says so every second, or is trying to reach Binance */
            if (z.fd >= 0 && t - z.heard_at > 15000 * MS) lost("relay silent");
        }

        int64_t sec = (z.replay ? z.vnow : now(CLOCK_REALTIME)) / (1000 * MS);
        if (sec != z.sec) z.sec = sec, z.dirty = 1;
        if (!clock) { draw_nothing(t); continue; }
        if (z.frame_w.n == 1 && t - z.stats_at > 1000 * MS) z.dirty = 1;    /* standing still: how long that took */
        navigate((t - z.nav_at) / 1e9, clock / z.h.dt);
        z.nav_at = t;
        if (!z.rebuild && heat_goto(&z.h, &z.tape, z.upto, z.end)) z.dirty = 1;
        double mid = heat_mid(&z.h);
        if (!isnan(mid) && !z.h.top) { heat_zoom(&z.h, mid * 0.001 / z.h.h); layout(); z.refit = 1; }
        if (z.h.top && !z.rebuild) scroll();
        if (z.rebuild) {
            rebuild();
            z.ref_at = t;                       /* it picked its colour scale */
        }
        z.by_hand = 0;
        if (t - z.ref_at > 1000 * MS) {          /* colour scale: checked every second, changed rarely */
            z.ref_at = t;
            if (heat_set_ref(&z.h, heat_sample_ref(&z.h))) z.dirty = 1;
        }
        if (!z.h.top) { draw_nothing(t); continue; }
        if (z.refit) continue;                  /* just opened: the first picture is the fitted one */
        if (z.dirty) draw();
    }
    if (z.t.gfx) gfx_forget_all();
    term_close(&z.t);
    heat_free(&z.h);
    return 0;
}
