CC = gcc
CFLAGS = -O2 -Wall -Werror -ffreestanding -fno-builtin -fno-pie \
         -fno-stack-protector -mno-red-zone -I$(USER_DIR)/libc/include
LDFLAGS = -static -nostdlib -no-pie -Wl,--build-id=none -Wl,-z,noexecstack

LIBC = $(wildcard $(USER_DIR)/libc/*.c) $(wildcard $(USER_DIR)/libc/*.S)
HEADERS = $(wildcard $(USER_DIR)/libc/include/*.h) \
          $(wildcard $(USER_DIR)/libc/include/sys/*.h)
SOURCES = $(wildcard src/*.c)

all: sbin/init

sbin/init: $(SOURCES) $(LIBC) $(HEADERS) $(USER_DIR)/test.mk Makefile
	mkdir -p sbin
	$(CC) $(CFLAGS) $(SOURCES) $(LIBC) $(LDFLAGS) -o $@

.PHONY: all
