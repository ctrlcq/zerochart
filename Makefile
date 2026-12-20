CC      ?= cc
CFLAGS  ?= -O2
WARN     = -std=c2x -Wall -Wextra -Wshadow -Wno-unused-parameter
LIBS     = -lssl -lcrypto -lm
PREFIX  ?= /usr/local

SRC = src/zqd.c src/binance.c src/book.c src/net.c src/zq.c
HDR = $(wildcard src/*.h)

zqd: $(SRC) $(HDR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ $(SRC) $(LIBS)

zqd-debug: $(SRC) $(HDR)
	$(CC) $(CPPFLAGS) -O1 -g -fsanitize=address,undefined $(WARN) $(LDFLAGS) -o $@ $(SRC) $(LIBS)

install: zqd
	install -Dm755 zqd $(DESTDIR)$(PREFIX)/bin/zqd

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/zqd

clean:
	rm -f zqd zqd-debug

.PHONY: install uninstall clean
