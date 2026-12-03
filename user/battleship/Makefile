USER_DIR := ..
CC ?= gcc
CFLAGS = -O2 -Wall -Werror -ffreestanding -fno-builtin -fno-pie -fno-stack-protector -mno-red-zone -I$(USER_DIR)/libc/include -I$(USER_DIR)/net
LDFLAGS = -static -nostdlib -no-pie -Wl,--build-id=none -Wl,-z,noexecstack
LIBC = $(wildcard $(USER_DIR)/libc/*.c) $(wildcard $(USER_DIR)/libc/*.S)

RDT = $(USER_DIR)/net/rdt.c $(USER_DIR)/net/rdt_conn.c

all: battleship

battleship: game.c thread.S $(LIBC) $(RDT) $(USER_DIR)/net/rdt.h $(USER_DIR)/net/rdt_conn.h
	$(CC) $(CPPFLAGS) $(CFLAGS) game.c thread.S $(LIBC) $(RDT) $(LDFLAGS) -o $@

clean:
	rm -f battleship
.PHONY: all clean
