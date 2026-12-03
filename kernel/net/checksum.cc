#include "net/checksum.h"
#include "net/bytes.h"

namespace net {

uint64_t csum_add(uint64_t sum, const void *data, size_t len) {
  const auto *p = static_cast<const uint8_t *>(data);
  while (len >= 2) {
    sum += get16(p);
    p += 2;
    len -= 2;
  }
  if (len == 1) {
    // pad with a zero byte: the odd byte is the high half
    sum += uint16_t(p[0]) << 8;
  }
  return sum;
}

uint16_t csum_finish(uint64_t sum) {
  while ((sum >> 16) != 0) {
    sum = (sum & 0xFFFF) + (sum >> 16);
  }
  return uint16_t(~sum);
}

} // namespace net
