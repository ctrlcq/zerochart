CC      ?= cc
CFLAGS  ?= -O2
WARN     = -std=c2x -Wall -Wextra -Wshadow -Wno-unused-parameter
DEBUG    = -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all
LIBS     = -lssl -lcrypto -lm
PREFIX  ?= /usr/local
# fish hands over PREFIX=~/.local as it is, and systemd doesn't know what ~ is
override PREFIX := $(patsubst ~/%,$(HOME)/%,$(PREFIX))
UNITS   ?= $(PREFIX)/share/systemd/user

LIB = src/binance.c src/book.c src/net.c src/past.c src/serve.c src/zq.c
HDR = $(wildcard src/*.h)

ZC  = src/zc.c src/heat.c src/term.c src/zq.c

all: zqd zc tests/zqtail

zqd: src/zqd.c $(LIB) $(HDR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ src/zqd.c $(LIB) $(LIBS)

zqd-debug: src/zqd.c $(LIB) $(HDR)
	$(CC) $(CPPFLAGS) $(DEBUG) $(WARN) $(LDFLAGS) -o $@ src/zqd.c $(LIB) $(LIBS)

zc: $(ZC) $(HDR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ $(ZC) -lm

zc-debug: $(ZC) $(HDR)
	$(CC) $(CPPFLAGS) $(DEBUG) $(WARN) $(LDFLAGS) -o $@ $(ZC) -lm

# A client: subscribes, checks everything it gets, measures the latency.
tests/zqtail: tests/zqtail.c src/zq.c src/book.c $(HDR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ tests/zqtail.c src/zq.c src/book.c -lm

tests/unit: tests/unit.c $(LIB) $(HDR)
	$(CC) $(CPPFLAGS) $(DEBUG) $(WARN) $(LDFLAGS) -o $@ tests/unit.c $(LIB) $(LIBS)

tests/zqcheck: tests/zqcheck.c src/zq.c src/book.c $(HDR)
	$(CC) $(CPPFLAGS) $(DEBUG) $(WARN) $(LDFLAGS) -o $@ tests/zqcheck.c src/zq.c src/book.c -lm

# Jumps back and forth through a .zq, checks every frame against one drawn from scratch.
tests/heatcheck: tests/heatcheck.c src/heat.c src/zq.c src/book.c $(HDR)
	$(CC) $(CPPFLAGS) $(DEBUG) $(WARN) $(LDFLAGS) -o $@ tests/heatcheck.c src/heat.c src/zq.c src/book.c -lm

# Serves a recording as if it were live, history included.
tests/zqplay: tests/zqplay.c $(LIB) $(HDR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ tests/zqplay.c $(LIB) $(LIBS)

# zqd against a fake Binance that breaks in every way it can.
FAKE = -DREST_HOST='"localhost"' -DWS_HOST='"localhost"' -DHTTPS_PORT='getenv("FAKE_PORT")'
tests/zqd-fake: src/zqd.c $(LIB) $(HDR)
	$(CC) $(CPPFLAGS) $(FAKE) $(DEBUG) $(WARN) $(LDFLAGS) -o $@ src/zqd.c $(LIB) $(LIBS)

faults: tests/zqd-fake tests/zqcheck
	python3 tests/faults.py

tests/bench:tests/bench.c $(LIB) $(HDR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ tests/bench.c $(LIB) $(LIBS)

# zc in a terminal that answers like kitty, timed. See bench/zcbench.c
bench/zcbench: bench/zcbench.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ bench/zcbench.c -lutil

bench: zc tests/zqplay bench/zcbench
	sh bench/run.sh $(ZQ)

test: tests/unit tests/zqcheck
	./tests/unit

install: zqd zc
	install -Dm755 zqd $(DESTDIR)$(PREFIX)/bin/zqd
	install -Dm755 zc $(DESTDIR)$(PREFIX)/bin/zc
	install -Dm644 zqd.1 $(DESTDIR)$(PREFIX)/share/man/man1/zqd.1
	install -Dm644 zc.1 $(DESTDIR)$(PREFIX)/share/man/man1/zc.1
	install -d $(DESTDIR)$(UNITS)
	sed 's|@BIN@|$(PREFIX)/bin|' zqd.service > $(DESTDIR)$(UNITS)/zqd.service

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/zqd $(DESTDIR)$(PREFIX)/bin/zc $(DESTDIR)$(UNITS)/zqd.service \
	      $(DESTDIR)$(PREFIX)/share/man/man1/zqd.1 $(DESTDIR)$(PREFIX)/share/man/man1/zc.1

clean:
	rm -rf zqd zqd-debug zc zc-debug tests/zqtail tests/unit tests/zqcheck tests/heatcheck tests/zqplay tests/zqd-fake tests/bench tests/out bench/zcbench

.PHONY: all bench test faults install uninstall clean
