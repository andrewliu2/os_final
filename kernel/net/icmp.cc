// ICMP (RFC 792), just enough for ping: echo requests (type 8) get an echo
// reply (type 0) with the same identifier, sequence number and data. Echo
// replies to our own requests go to the ping test (net/tasks.cc).

#include "net/checksum.h"
#include "net/stack.h"

namespace net {

namespace {

constexpr uint8_t ECHO_REPLY = 0;
constexpr uint8_t ECHO_REQUEST = 8;

} // namespace

void icmp_receive(uint32_t src, uint32_t dst, const uint8_t *msg,
                  uint16_t len) {
  count(stats.icmp_in);
  if (len < ICMP_HEADER || checksum(msg, len) != 0) {
    count(stats.icmp_bad);
    return;
  }
  const uint8_t type = msg[0];
  const uint8_t code = msg[1];

  if (type == ECHO_REQUEST && code == 0) {
    // Like Linux, ignore pings sent to a broadcast address.
    const Config cfg = config();
    if (dst != cfg.ip && !is_loopback(dst)) {
      return;
    }
    if (len > ETH_MTU - IP_HEADER) {
      return;
    }
    uint8_t packet[ETH_MTU];
    uint8_t *reply = packet + IP_HEADER;
    copy_bytes(reply, msg, len);
    reply[0] = ECHO_REPLY;
    reply[1] = 0;
    put16(reply + 2, 0);
    put16(reply + 2, checksum(reply, len));
    count(stats.echo_replies_sent);
    ip_output(src, IP_PROTO_ICMP, packet, len);
  } else if (type == ECHO_REPLY && code == 0) {
    ping_reply(src, get16(msg + 4), get16(msg + 6));
  }
}

int icmp_echo_request(uint32_t dst, uint16_t id, uint16_t seq,
                      uint16_t payload_len) {
  if (payload_len > ETH_MTU - IP_HEADER - ICMP_HEADER) {
    payload_len = ETH_MTU - IP_HEADER - ICMP_HEADER;
  }
  uint8_t packet[ETH_MTU];
  uint8_t *msg = packet + IP_HEADER;
  const uint16_t len = uint16_t(ICMP_HEADER + payload_len);
  msg[0] = ECHO_REQUEST;
  msg[1] = 0;
  put16(msg + 2, 0);
  put16(msg + 4, id);
  put16(msg + 6, seq);
  for (uint16_t i = 0; i < payload_len; i++) {
    msg[ICMP_HEADER + i] = uint8_t(0x10 + i); // like ping's pattern
  }
  put16(msg + 2, checksum(msg, len));
  return ip_output(dst, IP_PROTO_ICMP, packet, len);
}

} // namespace net
