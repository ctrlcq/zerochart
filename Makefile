CC      ?= cc
CFLAGS  ?= -O2
WARN     = -std=c2x -Wall -Wextra -Wshadow -Wno-unused-parameter
DEBUG    = -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all
LIBS     = -lssl -lcrypto -lm
PREFIX  ?= /usr/local

LIB = src/binance.c src/book.c src/net.c src/serve.c src/zq.c
HDR = $(wildcard src/*.h)

all: zqd tests/zqtail

zqd: src/zqd.c $(LIB) $(HDR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ src/zqd.c $(LIB) $(LIBS)

zqd-debug: src/zqd.c $(LIB) $(HDR)
	$(CC) $(CPPFLAGS) $(DEBUG) $(WARN) $(LDFLAGS) -o $@ src/zqd.c $(LIB) $(LIBS)

# A client: subscribes, checks everything it gets, measures the latency.
tests/zqtail: tests/zqtail.c src/zq.c src/book.c $(HDR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ tests/zqtail.c src/zq.c src/book.c -lm

tests/unit: tests/unit.c $(LIB) $(HDR)
	$(CC) $(CPPFLAGS) $(DEBUG) $(WARN) $(LDFLAGS) -o $@ tests/unit.c $(LIB) $(LIBS)

tests/zqcheck: tests/zqcheck.c src/zq.c src/book.c $(HDR)
	$(CC) $(CPPFLAGS) $(DEBUG) $(WARN) $(LDFLAGS) -o $@ tests/zqcheck.c src/zq.c src/book.c -lm

tests/bench: tests/bench.c $(LIB) $(HDR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ tests/bench.c $(LIB) $(LIBS)

test: tests/unit tests/zqcheck
	./tests/unit

install: zqd
	install -Dm755 zqd $(DESTDIR)$(PREFIX)/bin/zqd

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/zqd

clean:
	rm -rf zqd zqd-debug tests/zqtail tests/unit tests/zqcheck tests/bench tests/out

.PHONY: all test install uninstall clean
