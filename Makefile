CC := clang
SDK := $(shell if [ -d /Library/Developer/CommandLineTools/SDKs/MacOSX.sdk ]; then echo /Library/Developer/CommandLineTools/SDKs/MacOSX.sdk; fi)
SYSROOT_FLAG := $(if $(SDK),-isysroot $(SDK),)
CFLAGS := -O2 -Wall -Wextra -Werror $(SYSROOT_FLAG)

.PHONY: all test clean

all: scripts/guard

scripts/guard: scripts/guard.c
	$(CC) $(CFLAGS) $< -o $@

test: scripts/guard
	/usr/bin/python3 tests/test_guard.py

clean:
	rm -f scripts/guard
