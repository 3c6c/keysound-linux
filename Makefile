CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra
LDLIBS   = -lasound

PREFIX  ?= /usr/local
BINDIR  ?= $(PREFIX)/bin
DATADIR ?= $(PREFIX)/share/keysound

.PHONY: all clean install uninstall

all: keysound

keysound: keysound.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

install: all
	install -Dm755 keysound "$(DESTDIR)$(BINDIR)/keysound"
	install -Dm644 example-sound/click.wav "$(DESTDIR)$(DATADIR)/click.wav"

uninstall:
	rm -f "$(DESTDIR)$(BINDIR)/keysound" "$(DESTDIR)$(DATADIR)/click.wav"
	rmdir --ignore-fail-on-non-empty "$(DESTDIR)$(DATADIR)" 2>/dev/null || true

clean:
	rm -f keysound
