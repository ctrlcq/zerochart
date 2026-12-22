/* zcbench: run zc in a pseudo-terminal that answers like kitty, press keys at it, and time it.
 * The pictures zc sends are thrown away unread, so what's timed is zc's own work: kitty's isn't.
 *
 *   zcbench [-w secs] [-n keys] [-k script] [-q ms] [-g COLSxROWS] [-v] -- zc args...
 *
 * open      exec -> the first frame with the chart in it
 * live      with -w: zc following the market for that long, nobody touching it
 * key       key written -> the end of the first frame it causes. Then it waits for zc to go
 *           quiet (-q, 50 ms, not counted). It spins, so its own wake-up doesn't count against zc.
 * cpu       zc's CPU time (all its threads, from the scheduler) per key and per frame,
 *           the glides and rebuilds a key starts included
 * rss       zc's peak memory
 *
 * script: < > ^ v are the arrows, anything else is sent as that key. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fd, verbose;
static pid_t pid;
static double t0;

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void reply(const char *s) {
    if (write(fd, s, strlen(s)) < 0) {}
}

/* ---- the terminal: just enough of kitty for zc */

static struct {
    char apc[8192];             /* a graphics command, up to its payload's first 8 KB */
    size_t apc_len;
    char csi[64];
    size_t csi_len;
    int state;                  /* 0 text, 1 after ESC, 2 in a graphics command, 3 its ESC, 4 in a CSI */
    long frames, bytes, pictures;
    double frame_at;            /* when the last frame ended */
    int chart;                  /* that frame had the chart in it */
    int frame_chart;
} t;

static int unbase64(const char *s, size_t n, char *out) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    unsigned v = 0;
    int bits = 0, o = 0;
    for (size_t i = 0; i < n && s[i] != '='; i++) {
        const char *p = strchr(T, s[i]);
        if (!p || !s[i]) return -1;
        v = v << 6 | (unsigned)(p - T);
        if ((bits += 6) >= 8) out[o++] = (char)(v >> (bits -= 8));
        if (o > 200) return -1;
    }
    out[o] = 0;
    return o;
}

/* What kitty would do with it: answer the questions, and take the shared memory away. */
static void graphics(void) {
    char *semi = memchr(t.apc, ';', t.apc_len);
    size_t head = semi ? (size_t)(semi - t.apc) : t.apc_len;
    char h[256];
    snprintf(h, sizeof h, "%.*s", (int)(head < 255 ? head : 255), t.apc);
    if (strstr(h, "t=s") && semi) {
        char name[256];
        if (unbase64(semi + 1, t.apc_len - head - 1, name) > 0) shm_unlink(name);
    }
    if (strstr(h, "a=t") || strstr(h, "a=f") || strstr(h, "t=s")) t.pictures++;
    char *id = strstr(h, "i=");
    if (strstr(h, "a=p") && id && atoi(id + 2) >= 100 && atoi(id + 2) < 1000) t.frame_chart = 1;   /* the heatmap's strips */
    if (strstr(h, "a=q") || (strstr(h, "a=f") && strstr(h, "i=33"))) {
        char *i = strstr(h, "i="), r[64];
        snprintf(r, sizeof r, "\033_Gi=%d;OK\033\\", i ? atoi(i + 2) : 0);
        reply(r);
    }
}

static void csi(double at) {
    t.csi[t.csi_len] = 0;
    const char *c = t.csi;
    if (!strcmp(c, "?2026l")) {                 /* the frame's done */
        t.frames++;
        t.frame_at = at;
        t.chart = t.frame_chart;
        if (verbose) fprintf(stderr, "frame %ld at %.3f ms%s\n", t.frames, (at - t0) * 1e3, t.chart ? " (chart)" : "");
        t.frame_chart = 0;
    } else if (!strcmp(c, "?u")) reply("\033[?0u");
    else if (!strcmp(c, "?1016$p")) reply("\033[?1016;2$y");
    else if (!strcmp(c, "c")) reply("\033[?62;22c");
}

static void feed(const char *b, size_t n, double at) {
    t.bytes += (long)n;
    for (size_t i = 0; i < n; i++) {
        char ch = b[i];
        switch (t.state) {
        case 0: if (ch == '\033') t.state = 1; break;
        case 1:
            t.state = ch == '_' ? 2 : ch == '[' ? 4 : ch == '\033' ? 1 : 0;
            t.apc_len = t.csi_len = 0;
            break;
        case 2:
            if (ch == '\033') t.state = 3;
            else if (t.apc_len < sizeof t.apc) t.apc[t.apc_len++] = ch;
            break;
        case 3:
            if (ch == '\\') {
                if (t.apc_len && t.apc[0] == 'G') {
                    memmove(t.apc, t.apc + 1, --t.apc_len);
                    graphics();
                }
                t.state = 0;
            } else {
                if (t.apc_len < sizeof t.apc) t.apc[t.apc_len++] = '\033';
                if (t.apc_len < sizeof t.apc) t.apc[t.apc_len++] = ch;
                t.state = 2;
            }
            break;
        case 4:
            if (t.csi_len < sizeof t.csi - 1) t.csi[t.csi_len++] = ch;
            if (ch >= 0x40 && ch <= 0x7e) {
                csi(at);
                t.state = 0;
            }
            break;
        }
    }
}

/* Reads everything zc writes, spinning. Returns when `done` says so, or at `until`. */
static int pump(double until, int (*done)(double)) {
    static char buf[1 << 16];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        double at = now();
        if (n > 0) {
            feed(buf, (size_t)n, at);
            if (done && done(at)) return 1;
            continue;
        }
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) return -1;
        if (done && done(at)) return 1;
        if (at > until) return 0;
    }
}

static long want_frames;
static int has_frame(double at) { return t.frames >= want_frames; }
static int has_chart(double at) { return t.chart; }
static double still = 0.05;
static int quiet(double at) { return at - t.frame_at > still; }

/* ---- zc */

static int cmp(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static long peak_rss(void) {
    char path[64], line[256];
    snprintf(path, sizeof path, "/proc/%d/status", pid);
    FILE *f = fopen(path, "r");
    long kb = 0;
    while (f && fgets(line, sizeof line, f))
        if (sscanf(line, "VmHWM: %ld", &kb) == 1) break;
    if (f) fclose(f);
    return kb;
}

/* nanoseconds on CPU, summed over every thread */
static double cpu_ns(void) {
    char path[320];
    snprintf(path, sizeof path, "/proc/%d/task", pid);
    DIR *d = opendir(path);
    double sum = 0;
    for (struct dirent *e; d && (e = readdir(d));) {
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof path, "/proc/%d/task/%s/schedstat", pid, e->d_name);
        FILE *f = fopen(path, "r");
        double ns;
        if (f && fscanf(f, "%lf", &ns) == 1) sum += ns;
        if (f) fclose(f);
    }
    if (d) closedir(d);
    return sum;
}

/* A key like kitty sends it to a program that asked for press and release. */
static void press(char k) {
    char s[32];
    const char *arrow = strchr("^v><", k);
    if (arrow) snprintf(s, sizeof s, "\033[%c", "ABCD"[arrow - "^v><"]);
    else snprintf(s, sizeof s, "%c", k);
    reply(s);
}
static void release(char k) {
    char s[32];
    const char *arrow = strchr("^v><", k);
    if (arrow) snprintf(s, sizeof s, "\033[1;1:3%c", "ABCD"[arrow - "^v><"]);
    else snprintf(s, sizeof s, "\033[%d;1:3u", k);
    reply(s);
}

int main(int argc, char **argv) {
    int nkeys = 200, cols = 192, rows = 54, i = 1;
    double watch = 0;
    const char *script = "<>^v-+][cC";
    for (; i < argc && strcmp(argv[i], "--"); i++) {
        if (!strcmp(argv[i], "-n") && i + 1 < argc) nkeys = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-k") && i + 1 < argc) script = argv[++i];
        else if (!strcmp(argv[i], "-g") && i + 1 < argc) sscanf(argv[++i], "%dx%d", &cols, &rows);
        else if (!strcmp(argv[i], "-q") && i + 1 < argc) still = atof(argv[++i]) / 1e3;
        else if (!strcmp(argv[i], "-w") && i + 1 < argc) watch = atof(argv[++i]);
        else if (!strcmp(argv[i], "-v")) verbose = 1;
    }
    if (i + 1 >= argc) {
        fputs("usage: zcbench [-w secs] [-n keys] [-k script] [-q ms] [-g COLSxROWS] [-v] -- zc args...\n", stderr);
        return 2;
    }
    char **cmd = argv + i + 1;

    struct winsize ws = { (unsigned short)rows, (unsigned short)cols, (unsigned short)(cols * 10),
                          (unsigned short)(rows * 20) };      /* 10x20 pixel cells */
    t0 = now();
    pid = forkpty(&fd, NULL, NULL, &ws);
    if (pid < 0) { perror("forkpty"); return 1; }
    if (pid == 0) {
        setenv("TERM", "xterm-kitty", 1);
        execvp(cmd[0], cmd);
        _exit(127);
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    int ok = pump(t0 + 30, has_chart);
    double open = t.frame_at - t0;
    if (ok != 1) {
        fprintf(stderr, "%s: no chart in 30 s\n", cmd[0]);
        kill(pid, SIGKILL);
        return 1;
    }
    pump(now() + 2, quiet);                     /* whatever it does after opening */
    printf("open %7.1f ms", open * 1e3);

    double cpu0 = cpu_ns();
    long frames0 = t.frames, bytes0 = t.bytes;
    if (watch > 0) {                            /* following the market, nobody touching it */
        pump(now() + watch, NULL);
        double cpu = cpu_ns() - cpu0;
        long frames = t.frames - frames0;
        printf(" | live: %4.1f%% of a core, %3.0f frames/s, %4.0f us CPU/frame, %4.0f KB/s", cpu / watch / 1e7,
               frames / watch, frames ? cpu / (double)frames / 1e3 : 0, (t.bytes - bytes0) / watch / 1024);
        cpu0 = cpu_ns();
        frames0 = t.frames, bytes0 = t.bytes;
    }

    double *lat = calloc((size_t)nkeys + 1, sizeof *lat);
    int got = 0, len = (int)strlen(script);
    for (int k = 0; k < nkeys; k++) {
        char c = script[k % len];
        want_frames = t.frames + 1;
        double at = now();
        press(c);
        if (pump(at + 1, has_frame) == 1) lat[got++] = t.frame_at - at;
        if (verbose) fprintf(stderr, "key %c: %.0f us\n", c, (t.frame_at - at) * 1e6);
        release(c);
        pump(now() + 2, quiet);
    }
    double cpu = cpu_ns() - cpu0;
    long frames = t.frames - frames0, rss = peak_rss();
    kill(pid, SIGTERM);
    pump(now() + 1, NULL);
    waitpid(pid, NULL, 0);
    if (nkeys && !got) { fprintf(stderr, "\n%s: never answered a key\n", cmd[0]); return 1; }

    if (got) {
        qsort(lat, (size_t)got, sizeof *lat, cmp);
        printf(" | %-4s key p50 %6.0f us  p99 %6.0f us | cpu %6.0f us/key  %5.0f us/frame | %4.1f frames/key"
               " | %5.0f KB/key | %d/%d keys",
               script, lat[got / 2] * 1e6, lat[(int)(got * 0.99)] * 1e6, cpu / nkeys / 1e3,
               frames ? cpu / (double)frames / 1e3 : 0, (double)frames / nkeys,
               (double)(t.bytes - bytes0) / got / 1024, got, nkeys);
    }
    printf(" | %ld MB\n", rss / 1024);
    return 0;
}
