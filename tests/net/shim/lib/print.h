#pragma once

// Host stand-in for the kernel's lib/print.h: KPRINT with '?' placeholders,
// Dec for decimal, and bare unsigned integers in hex (like the kernel).

#include <cstdint>
#include <cstdio>
#include <type_traits>

#include "no_host_errno.h"

template <typename T> struct Dec {
  T value;
  Dec(T v) : value(v) {}
};

inline void do_print(const char *s) { std::fputs(s, stdout); }
inline void do_print(bool b) { std::fputs(b ? "true" : "false", stdout); }
inline void do_print(unsigned char v) { std::printf("%02x", v); }
inline void do_print(unsigned short v) { std::printf("%04x", v); }
inline void do_print(unsigned int v) { std::printf("%08x", v); }
inline void do_print(unsigned long v) { std::printf("%016lx", v); }
inline void do_print(unsigned long long v) { std::printf("%016llx", v); }

template <typename T> void do_print(Dec<T> d) {
  if constexpr (std::is_signed_v<T>) {
    std::printf("%lld", (long long)d.value);
  } else {
    std::printf("%llu", (unsigned long long)d.value);
  }
}

inline void host_kprint(const char *fmt) { std::fputs(fmt, stdout); }

template <typename T, typename... Rest>
void host_kprint(const char *fmt, T arg, Rest... rest) {
  while (*fmt != 0 && *fmt != '?') {
    std::putchar(*fmt++);
  }
  if (*fmt == '?') {
    do_print(arg);
    host_kprint(fmt + 1, rest...);
  }
}

#define KPRINT(str, ...) host_kprint(str __VA_OPT__(, ) __VA_ARGS__)
