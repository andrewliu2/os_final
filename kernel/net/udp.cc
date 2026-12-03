// UDP (RFC 768): an 8-byte header (source port, destination port, length,
// checksum) in front of the data. Incoming datagrams go up to the socket
// layer by destination port (udp_deliver, Part 3); outgoing ones come down
// from it (udp_send).
//
// The checksum covers a pseudo-header (source and destination address,
// protocol, UDP length) as well as the header and data. It's optional in
// IPv4: 0 means "not computed", so a computed 0 is sent as 0xFFFF (the same
// value in one's complement).

#include "lib/errno.h"
#include "net/checksum.h"
#include "net/stack.h"

namespace net {

void udp_receive(uint32_t src, uint32_t dst, const uint8_t *seg,
                 uint16_t len) {
  count(stats.udp_in);
  if (len < UDP_HEADER) {
    count(stats.udp_bad);
    return;
  }
  const uint16_t src_port = get16(seg + 0);
  const uint16_t dst_port = get16(seg + 2);
  const uint16_t length = get16(seg + 4);
  const uint16_t sum = get16(seg + 6);
  if (length < UDP_HEADER || length > len) {
    count(stats.udp_bad);
    return;
  }
  if (sum != 0) {
    const uint64_t s =
        csum_add(csum_pseudo(src, dst, IP_PROTO_UDP, length), seg, length);
    if (csum_finish(s) != 0) {
      count(stats.udp_bad);
      return;
    }
  }
  udp_deliver(dst_port, src, src_port, seg + UDP_HEADER,
              uint16_t(length - UDP_HEADER));
}

} // namespace net

int udp_send(uint16_t src_port, uint32_t dst_ip, uint16_t dst_port,
             const void *buf, uint16_t len) {
  using namespace net;
  if (len > UDP_MAX_PAYLOAD) {
    return int(Errno::EMSGSIZE);
  }
  uint8_t packet[ETH_MTU];
  uint8_t *seg = packet + IP_HEADER;
  const uint16_t length = uint16_t(UDP_HEADER + len);
  put16(seg + 0, src_port);
  put16(seg + 2, dst_port);
  put16(seg + 4, length);
  put16(seg + 6, 0);
  copy_bytes(seg + UDP_HEADER, buf, len);

  const uint32_t src_ip = source_for(dst_ip);
  uint16_t sum = csum_finish(
      csum_add(csum_pseudo(src_ip, dst_ip, IP_PROTO_UDP, length), seg, length));
  if (sum == 0) {
    sum = 0xFFFF;
  }
  put16(seg + 6, sum);

  count(stats.udp_out);
  const int r = ip_output(dst_ip, IP_PROTO_UDP, packet, length);
  return r < 0 ? r : int(len);
}
