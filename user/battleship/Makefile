USER_DIR := ..
CC ?= gcc
CFLAGS = -O2 -Wall -Werror -ffreestanding -fno-builtin -fno-pie -fno-stack-protector -mno-red-zone -I$(USER_DIR)/libc/include
LDFLAGS = -static -nostdlib -no-pie -Wl,--build-id=none -Wl,-z,noexecstack
LIBC = $(wildcard $(USER_DIR)/libc/*.c) $(wildcard $(USER_DIR)/libc/*.S)

all: battleship

battleship: game.c thread.S $(LIBC)
	$(CC) $(CPPFLAGS) $(CFLAGS) game.c thread.S $(LIBC) $(LDFLAGS) -o $@

clean:
	rm -f battleship
.PHONY: all clean
