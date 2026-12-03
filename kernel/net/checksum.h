#pragma once

// The Internet checksum (RFC 1071), used by IPv4, ICMP and UDP: the one's
// complement of the one's complement sum of the data as 16-bit big-endian
// words.
//
// Byte order: the words are read big-endian (net::get16) and the result is
// written big-endian (net::put16), so the host's little-endianness never
// shows up. (RFC 1071 notes the sum also works byte-swapped, but mixing the
// two conventions in one stack is how checksums end up wrong.)
//
// Checking a header: sum it with its checksum field in place. A correct one
// gives checksum(...) == 0.

#include <cstddef>
#include <cstdint>

namespace net {

// Adds len bytes to a running sum. Only the last piece may have an odd
// length (its last byte counts as the high half of a word).
uint64_t csum_add(uint64_t sum, const void *data, size_t len);

// Adds one 16-bit value (host order) to a running sum.
inline uint64_t csum_add16(uint64_t sum, uint16_t v) { return sum + v; }

// Adds a 32-bit value (host order), e.g. an IP address, as two words.
inline uint64_t csum_add32(uint64_t sum, uint32_t v) {
  return sum + (v >> 16) + (v & 0xFFFF);
}

// Folds the carries back in and complements: what goes in the header.
uint16_t csum_finish(uint64_t sum);

// The checksum of one buffer.
inline uint16_t checksum(const void *data, size_t len) {
  return csum_finish(csum_add(0, data, len));
}

// The sum of the pseudo-header UDP's checksum covers (RFC 768):
// source and destination address, protocol, and the UDP length.
inline uint64_t csum_pseudo(uint32_t src, uint32_t dst, uint8_t protocol,
                            uint16_t length) {
  uint64_t sum = 0;
  sum = csum_add32(sum, src);
  sum = csum_add32(sum, dst);
  sum = csum_add16(sum, protocol);
  sum = csum_add16(sum, length);
  return sum;
}

} // namespace net
