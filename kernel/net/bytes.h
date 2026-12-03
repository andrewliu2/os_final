#pragma once

// Reading and writing big-endian (network order) fields in a byte buffer.
//
// The stack never casts a buffer to a header struct: x86 is little-endian,
// and a received frame's fields aren't guaranteed to be aligned. Every field
// goes through these, one byte at a time, so the byte order is explicit.

#include <cstddef>
#include <cstdint>

namespace net {

inline uint16_t get16(const uint8_t *p) {
  return uint16_t((uint16_t(p[0]) << 8) | p[1]);
}

inline uint32_t get32(const uint8_t *p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
         (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

inline void put16(uint8_t *p, uint16_t v) {
  p[0] = uint8_t(v >> 8);
  p[1] = uint8_t(v);
}

inline void put32(uint8_t *p, uint32_t v) {
  p[0] = uint8_t(v >> 24);
  p[1] = uint8_t(v >> 16);
  p[2] = uint8_t(v >> 8);
  p[3] = uint8_t(v);
}

// An IPv4 address in host order: ipv4(10, 0, 0, 1) == 0x0A000001.
constexpr uint32_t ipv4(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
  return (uint32_t(a) << 24) | (uint32_t(b) << 16) | (uint32_t(c) << 8) |
         uint32_t(d);
}

constexpr uint32_t IP_BROADCAST = 0xFFFFFFFF;

inline bool is_loopback(uint32_t ip) { return (ip >> 24) == 127; }

using Mac = uint8_t[6];

constexpr uint8_t MAC_BROADCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

inline void mac_copy(uint8_t *dst, const uint8_t *src) {
  for (int i = 0; i < 6; i++) {
    dst[i] = src[i];
  }
}

inline bool mac_equal(const uint8_t *a, const uint8_t *b) {
  for (int i = 0; i < 6; i++) {
    if (a[i] != b[i]) {
      return false;
    }
  }
  return true;
}

inline void copy_bytes(void *dst, const void *src, size_t n) {
  auto *d = static_cast<uint8_t *>(dst);
  const auto *s = static_cast<const uint8_t *>(src);
  for (size_t i = 0; i < n; i++) {
    d[i] = s[i];
  }
}

} // namespace net
