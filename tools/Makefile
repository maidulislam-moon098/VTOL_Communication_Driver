# User-space helpers (Linux only: they use TIOCSETD, linux/tty.h, ptys).
CC     ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -std=c11

all: tellinkattach chaos_relay

tellinkattach: tellinkattach.c
	$(CC) $(CFLAGS) -o $@ $<

chaos_relay: chaos_relay.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f tellinkattach chaos_relay

.PHONY: all clean
