# SPDX-License-Identifier: GPL-3.0-or-later
# native-probe: load the Intel macOS dyld with our own Mach-O loader, trap
# its Darwin syscalls with seccomp, and log what it does.
CC ?= gcc
CFLAGS ?= -O1 -static -no-pie -Wall -Wextra -Wno-unused-parameter

all: native-probe

native-probe: native-probe.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f native-probe
