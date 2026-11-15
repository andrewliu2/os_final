#include "sys.h"

#define PAGE 4096
#define DATA "/data/shared.txt"

static void check(int ok, const char *message) {
  if (!ok) {
    say("*** failed: ");
    say(message);
    say("\n");
    sys_exit(1);
  }
}

static volatile char *map(long fd, long size, long offset, long flags) {
  long address = syscall6(9, 0, size, 3, flags, fd, offset);
  check(address > 0, "mmap");
  return (volatile char *)address;
}

static long open_file(void) {
  long fd = syscall6(2, (long)DATA, 0, 0, 0, 0, 0);
  check(fd >= 0, "open");
  return fd;
}

static void close_file(long fd) {
  check(syscall6(3, fd, 0, 0, 0, 0, 0) == 0, "close");
}

static void unmap(volatile char *p, long size) {
  check(syscall6(11, (long)p, size, 0, 0, 0, 0) == 0, "munmap");
}

int main(void) {
  long first = open_file();
  long second = open_file();
  volatile char *a = map(first, 2 * PAGE, 0, MAP_SHARED);
  volatile char *b = map(second, 2 * PAGE, 0, MAP_SHARED);
  volatile char *page = map(second, PAGE, PAGE, MAP_SHARED);

  for (long i = 0; i < 2 * PAGE; i++) {
    char expected = i < PAGE ? 'a' : 'b';
    check(a[i] == expected && b[i] == expected, "original file contents");
  }
  check(page[0] == 'b' && page[PAGE - 1] == 'b', "second page contents");
  say("*** original contents passed\n");

  a[0] = 'h';
  a[PAGE - 1] = 'i';
  a[PAGE] = 'j';
  a[2 * PAGE - 1] = 'k';
  check(b[0] == 'h' && b[PAGE - 1] == 'i' && b[PAGE] == 'j' &&
            b[2 * PAGE - 1] == 'k', "shared mappings see writes");
  check(page[0] == 'j' && page[PAGE - 1] == 'k', "shared file offset");
  page[1] = 'm';
  check(a[PAGE + 1] == 'm' && b[PAGE + 1] == 'm', "offset mapping writes back");
  say("*** shared file mappings passed\n");

  volatile char *shared = map(-1, PAGE, 0, MAP_SHARED | MAP_ANONYMOUS);
  shared[0] = 'p';
  long pid = syscall6(57, 0, 0, 0, 0, 0, 0);
  check(pid >= 0, "fork");
  if (pid == 0) {
    check(a[0] == 'h' && shared[0] == 'p', "child sees shared contents");
    a[2] = 'c';
    shared[0] = 'q';
    sys_exit(0);
  }
  int status = -1;
  check(syscall6(61, pid, (long)&status, 0, 0, 0, 0) == pid && status == 0,
        "child finished");
  check(a[2] == 'c' && b[2] == 'c', "child file write reaches parent");
  check(shared[0] == 'q', "child anonymous write reaches parent");
  say("*** shared mappings across fork passed\n");

  char contents[2 * PAGE];
  check(syscall6(0, second, (long)contents, sizeof(contents), 0, 0, 0) ==
            sizeof(contents), "read shared file");
  for (long i = 0; i < 2 * PAGE; i++) {
    check(contents[i] == a[i], "read sees mapped writes");
  }
  say("*** file reads see changes passed\n");

  unmap(a, 2 * PAGE);
  unmap(b, 2 * PAGE);
  unmap(page, PAGE);
  unmap(shared, PAGE);
  close_file(first);
  close_file(second);

  long again = open_file();
  volatile char *saved = map(again, 2 * PAGE, 0, MAP_SHARED);
  for (long i = 0; i < 2 * PAGE; i++) {
    check(saved[i] == contents[i], "page cache survives unmap and close");
  }
  unmap(saved, 2 * PAGE);
  close_file(again);
  say("*** remapping keeps changes passed\n");
  return 0;
}
