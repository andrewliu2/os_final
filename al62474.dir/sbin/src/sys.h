#pragma once

#define MAP_SHARED 1
#define MAP_ANONYMOUS 32

static inline long syscall6(long n, long a, long b, long c, long d, long e,
                            long f) {
  register long r10 __asm__("r10") = d;
  register long r8 __asm__("r8") = e;
  register long r9 __asm__("r9") = f;
  long ret;
  __asm__ volatile("syscall"
                   : "=a"(ret)
                   : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8),
                     "r"(r9)
                   : "rcx", "r11", "memory");
  return ret;
}

static inline __attribute__((noreturn)) void sys_exit(int code) {
  syscall6(231, code, 0, 0, 0, 0, 0);
  __builtin_unreachable();
}

static void say(const char *s) {
  long n = 0;
  while (s[n]) {
    n++;
  }
  while (n > 0) {
    long written = syscall6(1, 1, (long)s, n, 0, 0, 0);
    if (written <= 0) {
      sys_exit(1);
    }
    s += written;
    n -= written;
  }
}
