CC = gcc
CFLAGS = -O2 -Wall -Werror -ffreestanding -fno-builtin -fno-pie -fno-stack-protector -mno-red-zone
LDFLAGS = -static -nostdlib -no-pie -Wl,--build-id=none -Wl,-z,noexecstack

all: ../init

../init: init.c sys.h start.S Makefile
	$(CC) $(CFLAGS) init.c start.S $(LDFLAGS) -o $@

.PHONY: all
