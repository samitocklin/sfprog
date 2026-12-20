CC      ?= cc
CFLAGS  ?= -O2
WARN     = -std=gnu99 -Wall -Wextra
LDLIBS  += -lm
PREFIX  ?= /usr/local
DESTDIR ?=

all: sfprog

sfprog: sfprog.c
	$(CC) $(WARN) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

static: sfprog.c
	$(CC) $(WARN) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -static -o sfprog $< $(LDLIBS)

check: sfprog
	sh tests/run.sh ./sfprog

install: sfprog
	install -Dm755 sfprog $(DESTDIR)$(PREFIX)/sbin/sfprog
	install -Dm644 sfprog.8 $(DESTDIR)$(PREFIX)/share/man/man8/sfprog.8

stats: sfprog
	sh tools/eeprom-stats.sh ./sfprog eeproms > .stats.md
	awk '/<!-- stats:begin/{print; while ((getline l < ".stats.md") > 0) print l; skip=1; next} /<!-- stats:end/{skip=0} !skip' README.md > README.tmp && mv README.tmp README.md
	rm -f .stats.md

clean:
	rm -f sfprog

.PHONY: all static check stats install clean
