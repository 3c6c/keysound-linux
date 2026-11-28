CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra
LDLIBS   = -lasound

.PHONY: all clean

all: keysound

keysound: keysound.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f keysound
