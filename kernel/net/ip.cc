// IPv4 (RFC 791): checks and strips the header of incoming packets and
// hands them to ICMP (protocol 1) or UDP (17); builds the header of
// outgoing ones and finds the next hop.
//
// What it doesn't do: options (we never send them, and skip them when
// receiving), fragmentation (incoming fragments are dropped, outgoing
// packets carry DF and must fit in the MTU), and routing beyond "our subnet
// or the gateway".

#include "lib/errno.h"
#include "lib/print.h"
#include "net/checksum.h"
#include "net/stack.h"
#include "sched/atomic.h"
#include "sched/spin_lock.h"

namespace net {

namespace {

constexpr uint8_t TTL = 64;
constexpr uint16_t FLAG_DF = 0x4000;
constexpr uint16_t FLAG_MF = 0x2000;
constexpr uint16_t OFFSET_MASK = 0x1FFF;

constexpr uint32_t LOCALHOST = ipv4(127, 0, 0, 1);

SpinLock lock{};
bool configured = false; // config_ is set (lock)
Config config_{};
uint16_t next_id = 1; // the next packet's identification (lock)

bool mac_is_zero(const uint8_t *mac) {
  for (int i = 0; i < 6; i++) {
    if (mac[i] != 0) {
      return false;
    }
  }
  return true;
}

// Is dst one of ours?
bool for_us(const Config &cfg, uint32_t dst, bool from_loopback) {
  if (from_loopback) {
    return dst == cfg.ip || is_loopback(dst);
  }
  // (a 127.x.x.x packet from the wire is bogus: not for us)
  const uint32_t subnet_broadcast = cfg.ip | ~cfg.netmask;
  return dst == cfg.ip || dst == IP_BROADCAST || dst == subnet_broadcast;
}

void input(const uint8_t *p, uint16_t len, bool from_loopback) {
  count(stats.ip_in);
  if (len < IP_HEADER || (p[0] >> 4) != 4) {
    count(stats.ip_bad);
    return;
  }
  const uint16_t header = uint16_t((p[0] & 0x0F) * 4);
  const uint16_t total = get16(p + 2);
  // total < len is normal: Ethernet pads short frames to 60 bytes.
  if (header < IP_HEADER || header > len || total < header || total > len) {
    count(stats.ip_bad);
    return;
  }
  if (checksum(p, header) != 0) {
    count(stats.ip_bad);
    return;
  }
  const uint16_t fragment = get16(p + 6);
  if ((fragment & (FLAG_MF | OFFSET_MASK)) != 0) {
    // we don't reassemble, and never send anything big enough to need it
    count(stats.ip_fragments);
    return;
  }

  const uint8_t protocol = p[9];
  const uint32_t src = get32(p + 12);
  const uint32_t dst = get32(p + 16);
  const Config cfg = config();
  if (!for_us(cfg, dst, from_loopback)) {
    count(stats.ip_not_ours);
    return;
  }

  const uint8_t *payload = p + header;
  const uint16_t payload_len = uint16_t(total - header);
  switch (protocol) {
  case IP_PROTO_ICMP:
    icmp_receive(src, dst, payload, payload_len);
    break;
  case IP_PROTO_UDP:
    udp_receive(src, dst, payload, payload_len);
    break;
  default:
    break; // (TCP and friends: not here)
  }
}

} // namespace

Stats stats{};

void print_ip(uint32_t ip) {
  KPRINT("?.?.?.?", Dec(ip >> 24), Dec((ip >> 16) & 0xFF),
         Dec((ip >> 8) & 0xFF), Dec(ip & 0xFF));
}

Config config_for_mac(const uint8_t mac[6]) {
  constexpr uint32_t MASK_24 = 0xFFFFFF00;
  switch (mac[5]) {
  case 0x01:
    return Config{ipv4(10, 0, 0, 1), MASK_24, 0, ipv4(10, 0, 0, 2)};
  case 0x02:
    return Config{ipv4(10, 0, 0, 2), MASK_24, 0, ipv4(10, 0, 0, 1)};
  default:
    // QEMU user networking (-netdev user): the guest is 10.0.2.15, and
    // 10.0.2.2 is both the gateway and the host's own address.
    return Config{ipv4(10, 0, 2, 15), MASK_24, ipv4(10, 0, 2, 2),
                  ipv4(10, 0, 2, 2)};
  }
}

Config config() {
  {
    LockGuard g{lock};
    if (configured) {
      return config_;
    }
  }
  const uint8_t *mac = e1000_mac();
  const Config cfg = config_for_mac(mac);
  if (mac_is_zero(mac)) {
    return cfg; // the card isn't up yet: don't remember this one
  }
  bool first = false;
  {
    LockGuard g{lock};
    if (!configured) {
      config_ = cfg;
      configured = true;
      first = true;
    }
  }
  if (first) {
    KPRINT("net: mac ?:?:?:?:?:?, ip ", mac[0], mac[1], mac[2], mac[3],
           mac[4], mac[5]);
    print_ip(cfg.ip);
    KPRINT(", peer ");
    print_ip(cfg.peer);
    KPRINT("\n");
  }
  return cfg;
}

uint32_t source_for(uint32_t dst) {
  return is_loopback(dst) ? LOCALHOST : config().ip;
}

int ip_output(uint32_t dst, uint8_t protocol, uint8_t *packet,
              uint16_t payload_len) {
  if (payload_len > ETH_MTU - IP_HEADER) {
    return int(Errno::EMSGSIZE);
  }
  const Config cfg = config();
  const uint16_t total = uint16_t(IP_HEADER + payload_len);

  uint16_t id = 0;
  {
    LockGuard g{lock};
    id = next_id++;
  }

  uint8_t *h = packet;
  h[0] = 0x45; // version 4, 5 words of header
  h[1] = 0;    // DSCP/ECN
  put16(h + 2, total);
  put16(h + 4, id);
  put16(h + 6, FLAG_DF);
  h[8] = TTL;
  h[9] = protocol;
  put16(h + 10, 0);
  put32(h + 12, source_for(dst));
  put32(h + 16, dst);
  put16(h + 10, checksum(h, IP_HEADER));

  // to ourselves: never touches the card
  if (dst == cfg.ip || is_loopback(dst)) {
    count(stats.loopback);
    loopback(packet, total);
    return 0;
  }

  uint32_t next_hop;
  if (dst == IP_BROADCAST || dst == (cfg.ip | ~cfg.netmask)) {
    next_hop = IP_BROADCAST;
  } else if ((dst & cfg.netmask) == (cfg.ip & cfg.netmask)) {
    next_hop = dst; // on our link: straight to it
  } else if (cfg.gateway != 0) {
    next_hop = cfg.gateway;
  } else {
    count(stats.ip_no_route);
    return int(Errno::ENETUNREACH);
  }
  return arp_output(next_hop, packet, total);
}

void ip_loopback_input(const uint8_t *packet, uint16_t len) {
  input(packet, len, true);
}

void print_stats() {
  KPRINT("net: arp in ? out ? replies ? queued ? queue_full ?\n",
         Dec(stats.arp_in), Dec(stats.arp_out), Dec(stats.arp_replies_sent),
         Dec(stats.arp_queued), Dec(stats.arp_queue_full));
  KPRINT("net: ip in ? out ? bad ? not_ours ? fragments ? no_route ? "
         "loopback ?\n",
         Dec(stats.ip_in), Dec(stats.ip_out), Dec(stats.ip_bad),
         Dec(stats.ip_not_ours), Dec(stats.ip_fragments),
         Dec(stats.ip_no_route), Dec(stats.loopback));
  KPRINT("net: icmp in ? bad ? echo_replies ?, udp in ? out ? bad ?\n",
         Dec(stats.icmp_in), Dec(stats.icmp_bad),
         Dec(stats.echo_replies_sent), Dec(stats.udp_in), Dec(stats.udp_out),
         Dec(stats.udp_bad));
}

} // namespace net

void ip_receive(const void *buf, uint16_t len) {
  net::input(static_cast<const uint8_t *>(buf), len, false);
}

uint32_t net_local_ip() { return net::config().ip; }

uint32_t net_peer_ip() { return net::config().peer; }
