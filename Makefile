CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -std=c11

.PHONY: all test clean
all: wind-lsp

wind-lsp: src/main.c
	$(CC) $(CFLAGS) $< -o $@

test: wind-lsp
	python3 tests/test_fake_wind.py
	@if [ -x ../bin/wind ] || command -v wind >/dev/null 2>&1; then \
		python3 tests/test_lsp.py; \
	else \
		echo "no wind binary, skipping the end-to-end test"; \
	fi

clean:
	rm -f wind-lsp
