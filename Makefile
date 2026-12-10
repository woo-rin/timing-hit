CC ?= gcc
CFLAGS ?= -Wall -Wextra -O2 -std=c11

server: server.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f server

.PHONY: clean
