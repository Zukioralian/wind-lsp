CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -std=c11

.PHONY: all clean
all: wind-lsp

wind-lsp: src/main.c
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -f wind-lsp
