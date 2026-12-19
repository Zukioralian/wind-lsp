CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -std=c11

.PHONY: all test clean
all: wind-lsp

wind-lsp: src/main.c
	$(CC) $(CFLAGS) $< -o $@

test: wind-lsp
	python3 tests/test_lsp.py

clean:
	rm -f wind-lsp
