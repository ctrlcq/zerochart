/* Offline tests: no network, runs in a second. `make test` */
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../src/binance.h"

static int fails;
#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            fprintf(stderr, "  %s:%d: %s\n", __FILE__, __LINE__, #c);     \
            fails++;                                                      \
        }                                                                 \
    } while (0)

/* Must give exactly what strtod gives, or prices drift by a hair and stop matching. */
static void test_decimal(void) {
    srand(7);
    char s[64];
    int wrong = 0;
    for (int i = 0; i < 1000000 && wrong < 5; i++) {
        int k = 0, whole = rand() % 13, frac = rand() % 9;
        s[k++] = (char)('0' + rand() % 10);
        for (int j = 1; j < whole; j++) s[k++] = (char)('0' + rand() % 10);
        if (frac) {
            s[k++] = '.';
            for (int j = 0; j < frac; j++) s[k++] = (char)('0' + rand() % 10);
        }
        s[k] = '"';
        s[k + 1] = 0;
        const char *end;
        double a = parse_decimal(s, &end), b = strtod(s, NULL);
        if (a != b || end != s + k) {
            fprintf(stderr, "  decimal %s: %.17g, strtod %.17g\n", s, a, b);
            wrong++;
        }
    }
    CHECK(!wrong);
    const char *end, *big = "123456789012345678901.5\"";      /* too long: falls back to strtod */
    CHECK(parse_decimal(big, &end) == strtod(big, NULL) && *end == '"');
    CHECK(parse_decimal("0.00000000\"", &end) == 0);
    CHECK(parse_decimal("46384.93000000\"", &end) == 46384.93);
}

static void test_book(void) {
    struct book b = { 0 };
    book_clear(&b);
    uint64_t id, id2;
    CHECK(book_set(&b, ZQ_BID, 100.5, 2, &id) == ZQ_A);
    CHECK(book_set(&b, ZQ_BID, 100.5, 2, &id2) == -1);                   /* same size: nothing */
    CHECK(book_set(&b, ZQ_BID, 100.5, 3, &id2) == ZQ_M && id2 == id);
    CHECK(book_set(&b, ZQ_BID, 100.5, 0, &id2) == ZQ_C && id2 == id);
    CHECK(book_set(&b, ZQ_BID, 100.5, 0, &id2) == -1);                   /* already gone */
    CHECK(book_set(&b, ZQ_BID, 100.5, 1, &id2) == ZQ_A && id2 == id);    /* back, same id */
    CHECK(book_set(&b, ZQ_ASK, 100.5, 1, &id2) == ZQ_A && id2 != id);    /* other side, own id */
    CHECK(book_set(&b, ZQ_ASK, 101, 0, &id2) == -1);                     /* removing what isn't there */

    /* enough levels to make the table grow twice */
    book_clear(&b);
    int bad = 0;
    for (int i = 0; i < 600000; i++) bad += book_set(&b, ZQ_BID, i * 0.01, i + 1, &id) != ZQ_A;
    for (int i = 0; i < 600000; i++) {
        const struct level *l = book_find(&b, ZQ_BID, i * 0.01);
        bad += !l || l->size != i + 1 || l->id != (uint64_t)i + 1;
    }
    CHECK(!bad);
    CHECK(!book_find(&b, ZQ_ASK, 0.01));
    book_free(&b);
}

static struct zq_event ev(int i, int flags) {
    return zq_ev(1700000000000000000LL + i, i % 3 ? ZQ_A : ZQ_T, i % 2, 100 + i, i, (uint64_t)i << 40, flags);
}

static void test_file(void) {
    mkdir("tests/out", 0755);
    const char *path = "tests/out/unit.zq";
    unlink(path);
    struct zq_file f, again;
    CHECK(!zq_create(&f, path, "{\"symbol\":\"X\"}"));
    CHECK(zq_create(&again, path, "{}") && errno == EEXIST);       /* never overwrites */
    zq_close(&f);
    unlink(path);

    CHECK(!zq_create(&f, path, "{\"symbol\":\"X\"}"));
    struct zq_event all[1000];
    for (int i = 0; i < 1000; i++) all[i] = ev(i, i % 10 == 9 ? 0 : ZQ_MORE);
    zq_write(&f, all, 1000);
    zq_close(&f);

    struct zq_data d;
    CHECK(!zq_load(&d, path));
    CHECK(d.count == 1000 && !d.truncated);
    CHECK(d.json_len == 14 && !memcmp(d.json, "{\"symbol\":\"X\"}", 14));
    CHECK(!memcmp(d.events, all, sizeof all));
    CHECK(zq_id(&d.events[999]) == 999ull << 40);
    zq_unload(&d);

    /* a crash: events on disk, header never finished, cut in the middle of a batch */
    unlink(path);
    CHECK(!zq_create(&f, path, "{}"));
    zq_write(&f, all, 1000);
    struct zq_event half[5];
    for (int i = 0; i < 5; i++) half[i] = ev(i, ZQ_MORE);
    zq_write(&f, half, 5);
    fclose(f.f);
    CHECK(!zq_load(&d, path));
    CHECK(d.truncated && d.count == 1000);
    zq_unload(&d);

    FILE *junk = fopen(path, "wb");
    fwrite("NOPE0000000000000000000000000000", 1, 32, junk);
    fclose(junk);
    CHECK(zq_load(&d, path));
    unlink(path);
}

static void handle(struct binance *b, const char *m) { CHECK(binance_handle(b, m, strlen(m)) == 0); }

static void test_binance(void) {
    struct binance b;
    memset(&b, 0, sizeof b);
    b.ws.fd = -1;
    book_clear(&b.book);
    b.state = LIVE;
    b.last_u = 100;

    handle(&b, "{\"stream\":\"btcusdt@depth@100ms\",\"data\":{\"e\":\"depthUpdate\",\"E\":1700000000000,"
               "\"s\":\"BTCUSDT\",\"U\":101,\"u\":103,\"b\":[[\"100.00\",\"1.5\"],[\"99.99\",\"0.00\"]],"
               "\"a\":[[\"100.01\",\"2\"]]}}");
    CHECK(b.kind == MSG_DEPTH && b.last_u == 103);
    CHECK(b.nev == 2);                                     /* 99.99 at 0 wasn't there: no event */
    CHECK(zq_action(&b.ev[0]) == ZQ_A && zq_side(&b.ev[0]) == ZQ_BID && b.ev[0].price == 100 && b.ev[0].size == 1.5);
    CHECK(zq_flags(&b.ev[0]) == ZQ_MORE);
    CHECK(zq_action(&b.ev[1]) == ZQ_A && zq_side(&b.ev[1]) == ZQ_ASK && zq_flags(&b.ev[1]) == 0);
    CHECK(b.ev[0].ts == 1700000000000000000LL);
    uint64_t bid_id = zq_id(&b.ev[0]);

    handle(&b, "{\"stream\":\"x\",\"data\":{\"e\":\"depthUpdate\",\"E\":1,\"U\":90,\"u\":100,\"b\":[[\"5\",\"5\"]],\"a\":[]}}");
    CHECK(b.nev == 0 && b.dropped == 1 && b.last_u == 103);            /* older than the book */

    handle(&b, "{\"stream\":\"x\",\"data\":{\"e\":\"depthUpdate\",\"E\":1700000000100,\"U\":104,\"u\":104,"
               "\"b\":[[\"100.00\",\"0.00000000\"]],\"a\":[]}}");
    CHECK(b.nev == 1 && zq_action(&b.ev[0]) == ZQ_C && zq_id(&b.ev[0]) == bid_id && zq_flags(&b.ev[0]) == 0);

    handle(&b, "{\"stream\":\"btcusdt@trade\",\"data\":{\"e\":\"trade\",\"E\":1700000000500,\"s\":\"BTCUSDT\","
               "\"t\":1,\"p\":\"100.01\",\"q\":\"0.5\",\"T\":1700000000499,\"m\":true,\"M\":true}}");
    CHECK(b.kind == MSG_TRADE && b.nev == 1);
    CHECK(zq_action(&b.ev[0]) == ZQ_T && zq_side(&b.ev[0]) == ZQ_ASK);  /* buyer was maker: a seller hit */
    CHECK(b.ev[0].price == 100.01 && b.ev[0].size == 0.5 && zq_id(&b.ev[0]) == 0);

    handle(&b, "{\"stream\":\"btcusdt@trade\",\"data\":{\"e\":\"trade\",\"E\":1700000000600,\"p\":\"100.02\","
               "\"q\":\"1\",\"m\":false}}");
    CHECK(zq_side(&b.ev[0]) == ZQ_BID);

    handle(&b, "{\"result\":null,\"id\":1}");                          /* not market data */
    CHECK(b.kind == MSG_NONE && b.nev == 0);

    b.nev = 0;
    CHECK(binance_snapshot_events(&b, 42) == 2);                       /* R + the one ask left */
    CHECK(zq_action(&b.ev[0]) == ZQ_R && isnan(b.ev[0].price) && zq_flags(&b.ev[0]) == (ZQ_SNAPSHOT | ZQ_MORE));
    CHECK(zq_action(&b.ev[1]) == ZQ_A && b.ev[1].price == 100.01 && zq_flags(&b.ev[1]) == ZQ_SNAPSHOT);
    binance_close(&b);
}

int main(void) {
    struct { const char *name; void (*fn)(void); } tests[] = {
        { "decimal", test_decimal }, { "book", test_book }, { "file", test_file }, { "binance", test_binance },
    };
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        int before = fails;
        tests[i].fn();
        printf("%-8s %s\n", tests[i].name, fails == before ? "ok" : "FAIL");
    }
    return fails != 0;
}
