// Host tests for the kernel's protocol stack (kernel/net): the same .cc
// files the kernel builds, compiled with the host compiler against fakes of
// the driver (eth_send, e1000_mac) and the socket layer (udp_deliver).
//
//   test_net <vm1|vm2|slirp> [frames.pcap]
//
// The mode picks the MAC, and so the addresses (see net::config_for_mac).
// Every frame the stack sends, and every frame a test injects, goes to the
// pcap file, so an independent parser can check it: run.sh has tcpdump -vv
// verify every IPv4, ICMP and UDP checksum in it.
//
// The packets the tests inject are built by the helpers below, which share
// no code with the stack, so a bug on one side can't hide one on the other.

// The kernel's errno values, captured before a host header can #define
// ENOBUFS and friends to the host's numbers.
#include "lib/errno.h"
constexpr int K_EMSGSIZE = int(Errno::EMSGSIZE);
constexpr int K_ENOBUFS = int(Errno::ENOBUFS);
constexpr int K_ENETUNREACH = int(Errno::ENETUNREACH);

#include "net/checksum.h"
#include "net/stack.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace net;
using Bytes = std::vector<uint8_t>;

////////////////////////////////////////////////////////////////////////////
// Checking
////////////////////////////////////////////////////////////////////////////

static int checks = 0;
static int failures = 0;
static const char *current_test = "";

#define CHECK(cond)                                                            \
  do {                                                                         \
    checks++;                                                                  \
    if (!(cond)) {                                                             \
      failures++;                                                              \
      std::printf("  FAIL %s:%d [%s] %s\n", __FILE__, __LINE__, current_test, \
                  #cond);                                                      \
    }                                                                          \
  } while (0)

#define CHECK_EQ(a, b)                                                         \
  do {                                                                         \
    checks++;                                                                  \
    const auto va_ = (a);                                                      \
    const auto vb_ = (b);                                                      \
    if (!(va_ == vb_)) {                                                       \
      failures++;                                                              \
      std::printf("  FAIL %s:%d [%s] %s == %s (0x%llx vs 0x%llx)\n",          \
                  __FILE__, __LINE__, current_test, #a, #b,                    \
                  (unsigned long long)va_, (unsigned long long)vb_);           \
    }                                                                          \
  } while (0)

////////////////////////////////////////////////////////////////////////////
// The pcap file (libpcap's format, Ethernet link type)
////////////////////////////////////////////////////////////////////////////

// sent: only what the stack sent (every checksum in it must be right).
// all: that plus what the tests injected, some broken on purpose.
static FILE *pcap_sent = nullptr;
static FILE *pcap_all = nullptr;
static uint32_t pcap_clock = 0;

static FILE *pcap_open(const std::string &path) {
  FILE *pcap = std::fopen(path.c_str(), "wb");
  if (pcap == nullptr) {
    std::perror(path.c_str());
    std::exit(2);
  }
  const uint32_t magic = 0xa1b2c3d4;
  const uint16_t major = 2, minor = 4;
  const uint32_t zone = 0, sigfigs = 0, snaplen = 65535, linktype = 1;
  std::fwrite(&magic, 4, 1, pcap);
  std::fwrite(&major, 2, 1, pcap);
  std::fwrite(&minor, 2, 1, pcap);
  std::fwrite(&zone, 4, 1, pcap);
  std::fwrite(&sigfigs, 4, 1, pcap);
  std::fwrite(&snaplen, 4, 1, pcap);
  std::fwrite(&linktype, 4, 1, pcap);
  return pcap;
}

static void pcap_frame(FILE *pcap, const uint8_t dst[6], const uint8_t src[6],
                       uint16_t type, const uint8_t *payload, size_t len) {
  if (pcap == nullptr) {
    return;
  }
  Bytes f(dst, dst + 6);
  f.insert(f.end(), src, src + 6);
  f.push_back(uint8_t(type >> 8));
  f.push_back(uint8_t(type));
  f.insert(f.end(), payload, payload + len);
  while (f.size() < 60) {
    f.push_back(0); // what the driver's padding looks like
  }
  const uint32_t sec = 1700000000, usec = pcap_clock++;
  const uint32_t n = uint32_t(f.size());
  std::fwrite(&sec, 4, 1, pcap);
  std::fwrite(&usec, 4, 1, pcap);
  std::fwrite(&n, 4, 1, pcap);
  std::fwrite(&n, 4, 1, pcap);
  std::fwrite(f.data(), 1, f.size(), pcap);
}

////////////////////////////////////////////////////////////////////////////
// Fakes of Part 1, Part 3 and the kernel's hooks
////////////////////////////////////////////////////////////////////////////

static uint8_t my_mac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x01};
static uint8_t PEER_MAC[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x02}; // the other VM
static const uint8_t OTHER_MAC[6] = {0x52, 0x54, 0x00, 0xaa, 0xbb, 0xcc};
static uint64_t clock_ms = 1000;
static int eth_result = 0; // what the fake eth_send returns

struct Frame {
  uint8_t dst[6];
  uint16_t type;
  Bytes payload;
};
static std::vector<Frame> sent;

struct Delivery {
  uint16_t dst_port;
  uint32_t src_ip;
  uint16_t src_port;
  std::string data;
};
static std::vector<Delivery> delivered;

static std::vector<Bytes> looped;

struct Pong {
  uint32_t src;
  uint16_t id, seq;
};
static std::vector<Pong> pongs;

int eth_send(const uint8_t dst[6], uint16_t type, const void *buf,
             uint16_t len) {
  const auto *p = static_cast<const uint8_t *>(buf);
  Frame f;
  std::memcpy(f.dst, dst, 6);
  f.type = type;
  f.payload.assign(p, p + len);
  sent.push_back(f);
  pcap_frame(pcap_sent, dst, my_mac, type, p, len);
  pcap_frame(pcap_all, dst, my_mac, type, p, len);
  return eth_result;
}

const uint8_t *e1000_mac() { return my_mac; }

void udp_deliver(uint16_t dst_port, uint32_t src_ip, uint16_t src_port,
                 const void *buf, uint16_t len) {
  const auto *p = static_cast<const char *>(buf);
  delivered.push_back({dst_port, src_ip, src_port, std::string(p, len)});
}

namespace net {
uint64_t now_ms() { return clock_ms; }
void loopback(const uint8_t *packet, uint16_t len) {
  looped.emplace_back(packet, packet + len);
}
void ping_reply(uint32_t src, uint16_t id, uint16_t seq) {
  pongs.push_back({src, id, seq});
}
} // namespace net

// What the loopback task does in the kernel.
static void run_loopback() {
  auto q = std::move(looped);
  looped.clear();
  for (auto &p : q) {
    ip_loopback_input(p.data(), uint16_t(p.size()));
  }
}

////////////////////////////////////////////////////////////////////////////
// Independent packet builders and readers
////////////////////////////////////////////////////////////////////////////

static uint16_t rd16(const Bytes &b, size_t at) {
  return uint16_t((b[at] << 8) | b[at + 1]);
}
static uint32_t rd32(const Bytes &b, size_t at) {
  return (uint32_t(b[at]) << 24) | (uint32_t(b[at + 1]) << 16) |
         (uint32_t(b[at + 2]) << 8) | b[at + 3];
}
static void wr16(Bytes &b, size_t at, uint16_t v) {
  b[at] = uint8_t(v >> 8);
  b[at + 1] = uint8_t(v);
}
static void wr32(Bytes &b, size_t at, uint32_t v) {
  for (int i = 0; i < 4; i++) {
    b[at + i] = uint8_t(v >> (24 - 8 * i));
  }
}

// RFC 1071, written out separately from net/checksum.cc.
static uint16_t ref_checksum(const Bytes &b, size_t at, size_t len,
                             uint32_t initial = 0) {
  uint32_t sum = initial;
  for (size_t i = 0; i + 1 < len; i += 2) {
    sum += uint32_t(b[at + i]) * 256 + b[at + i + 1];
  }
  if (len % 2 == 1) {
    sum += uint32_t(b[at + len - 1]) * 256;
  }
  while (sum > 0xFFFF) {
    sum = (sum & 0xFFFF) + (sum >> 16);
  }
  return uint16_t(~sum & 0xFFFF);
}

static uint32_t ref_pseudo(uint32_t src, uint32_t dst, uint8_t proto,
                           uint16_t len) {
  return (src >> 16) + (src & 0xFFFF) + (dst >> 16) + (dst & 0xFFFF) + proto +
         len;
}

static Bytes make_ip(uint32_t src, uint32_t dst, uint8_t proto,
                     const Bytes &payload, uint16_t frag = 0x4000) {
  Bytes p(20 + payload.size());
  p[0] = 0x45;
  wr16(p, 2, uint16_t(p.size()));
  wr16(p, 4, 0x1234);
  wr16(p, 6, frag);
  p[8] = 64;
  p[9] = proto;
  wr32(p, 12, src);
  wr32(p, 16, dst);
  wr16(p, 10, ref_checksum(p, 0, 20));
  std::copy(payload.begin(), payload.end(), p.begin() + 20);
  return p;
}

static Bytes make_udp(uint32_t src, uint32_t dst, uint16_t sport,
                      uint16_t dport, const std::string &data,
                      bool with_checksum = true) {
  Bytes u(8 + data.size());
  wr16(u, 0, sport);
  wr16(u, 2, dport);
  wr16(u, 4, uint16_t(u.size()));
  std::copy(data.begin(), data.end(), u.begin() + 8);
  if (with_checksum) {
    uint16_t c = ref_checksum(u, 0, u.size(),
                              ref_pseudo(src, dst, 17, uint16_t(u.size())));
    wr16(u, 6, c == 0 ? 0xFFFF : c);
  }
  return make_ip(src, dst, 17, u);
}

static Bytes make_icmp(uint32_t src, uint32_t dst, uint8_t type, uint16_t id,
                       uint16_t seq, const std::string &data) {
  Bytes m(8 + data.size());
  m[0] = type;
  wr16(m, 4, id);
  wr16(m, 6, seq);
  std::copy(data.begin(), data.end(), m.begin() + 8);
  wr16(m, 2, ref_checksum(m, 0, m.size()));
  return make_ip(src, dst, 1, m);
}

static Bytes make_arp(uint16_t op, const uint8_t sha[6], uint32_t spa,
                      const uint8_t tha[6], uint32_t tpa) {
  Bytes a(28);
  wr16(a, 0, 1);
  wr16(a, 2, 0x0800);
  a[4] = 6;
  a[5] = 4;
  wr16(a, 6, op);
  std::copy(sha, sha + 6, a.begin() + 8);
  wr32(a, 14, spa);
  std::copy(tha, tha + 6, a.begin() + 18);
  wr32(a, 24, tpa);
  return a;
}

// A frame from the wire: padded to Ethernet's minimum, like the driver
// would hand it up, then to arp_receive or ip_receive.
static void inject(const uint8_t src_mac[6], uint16_t type, Bytes payload,
                   const uint8_t *dst_mac = nullptr) {
  while (payload.size() < 46) {
    payload.push_back(0);
  }
  pcap_frame(pcap_all, dst_mac ? dst_mac : my_mac, src_mac, type,
             payload.data(), payload.size());
  if (type == ETHERTYPE_ARP) {
    arp_receive(payload.data(), uint16_t(payload.size()));
  } else {
    ip_receive(payload.data(), uint16_t(payload.size()));
  }
}

static bool mac_is(const uint8_t *a, const uint8_t *b) {
  return std::memcmp(a, b, 6) == 0;
}

// Checks an IPv4 packet the stack sent; returns its payload offset.
static size_t check_ip(const Bytes &p, uint32_t src, uint32_t dst,
                       uint8_t proto) {
  CHECK(p.size() >= 20);
  CHECK_EQ(p[0], 0x45);
  CHECK_EQ(rd16(p, 2), p.size());
  CHECK_EQ(rd16(p, 6), 0x4000); // DF, not a fragment
  CHECK_EQ(p[8], 64);
  CHECK_EQ(p[9], proto);
  CHECK_EQ(rd32(p, 12), src);
  CHECK_EQ(rd32(p, 16), dst);
  CHECK_EQ(ref_checksum(p, 0, 20), 0);
  return 20;
}

static void check_udp(const Bytes &p, uint32_t src, uint32_t dst,
                      uint16_t sport, uint16_t dport, const std::string &data) {
  const size_t at = check_ip(p, src, dst, 17);
  CHECK_EQ(rd16(p, at + 0), sport);
  CHECK_EQ(rd16(p, at + 2), dport);
  CHECK_EQ(rd16(p, at + 4), 8 + data.size());
  CHECK(rd16(p, at + 6) != 0); // we always compute it
  CHECK_EQ(ref_checksum(p, at, p.size() - at,
                        ref_pseudo(src, dst, 17, uint16_t(p.size() - at))),
           0);
  CHECK(std::string(p.begin() + long(at) + 8, p.end()) == data);
}

////////////////////////////////////////////////////////////////////////////
// The tests
////////////////////////////////////////////////////////////////////////////

static Config cfg;

static void reset() {
  arp_reset();
  sent.clear();
  delivered.clear();
  looped.clear();
  pongs.clear();
  eth_result = 0;
  clock_ms += 10000; // anything queued before is stale
}

// Teaches the stack the peer's MAC (it asks us who we are).
static void learn_peer() {
  inject(PEER_MAC, ETHERTYPE_ARP,
         make_arp(1, PEER_MAC, cfg.peer, MAC_BROADCAST, cfg.ip),
         MAC_BROADCAST);
  sent.clear();
}

static void test_checksum() {
  current_test = "checksum";
  // RFC 1071 section 3's example: the sum is 0xddf2
  const uint8_t rfc[] = {0x00, 0x01, 0xf2, 0x03, 0xf4, 0xf5, 0xf6, 0xf7};
  CHECK_EQ(checksum(rfc, sizeof(rfc)), uint16_t(~0xddf2));
  // an odd length: the last byte is the high half of a word
  const uint8_t odd[] = {0x01};
  CHECK_EQ(checksum(odd, 1), 0xfeff);
  // a real IPv4 header (Wikipedia's example): its checksum is 0xb861
  uint8_t header[] = {0x45, 0x00, 0x00, 0x73, 0x00, 0x00, 0x40,
                      0x00, 0x40, 0x11, 0x00, 0x00, 0xc0, 0xa8,
                      0x00, 0x01, 0xc0, 0xa8, 0x00, 0xc7};
  CHECK_EQ(checksum(header, 20), 0xb861);
  header[10] = 0xb8;
  header[11] = 0x61;
  CHECK_EQ(checksum(header, 20), 0); // a correct header sums to 0
  // split sums agree with one big sum
  uint64_t s = csum_add(0, header, 8);
  s = csum_add(s, header + 8, 12);
  CHECK_EQ(csum_finish(s), 0);
  // empty
  CHECK_EQ(checksum(header, 0), 0xffff);
  // carries fold more than once: all 0xff
  Bytes ones(1000, 0xff);
  CHECK_EQ(checksum(ones.data(), ones.size()), ref_checksum(ones, 0, 1000));
}

static void test_byte_order() {
  current_test = "byte order";
  uint8_t b[4];
  put16(b, 4390);
  CHECK_EQ(b[0], 0x11);
  CHECK_EQ(b[1], 0x26);
  CHECK_EQ(get16(b), 4390);
  put32(b, ipv4(10, 0, 0, 2));
  CHECK_EQ(b[0], 10);
  CHECK_EQ(b[3], 2);
  CHECK_EQ(get32(b), 0x0A000002u);
}

static void test_config() {
  current_test = "config";
  const uint8_t m1[6] = {0x52, 0x54, 0, 0x12, 0x34, 0x01};
  const uint8_t m2[6] = {0x52, 0x54, 0, 0x12, 0x34, 0x02};
  const uint8_t m3[6] = {0x52, 0x54, 0, 0x12, 0x34, 0x56};
  CHECK_EQ(config_for_mac(m1).ip, ipv4(10, 0, 0, 1));
  CHECK_EQ(config_for_mac(m1).peer, ipv4(10, 0, 0, 2));
  CHECK_EQ(config_for_mac(m1).gateway, 0u);
  CHECK_EQ(config_for_mac(m2).ip, ipv4(10, 0, 0, 2));
  CHECK_EQ(config_for_mac(m2).peer, ipv4(10, 0, 0, 1));
  CHECK_EQ(config_for_mac(m3).ip, ipv4(10, 0, 2, 15));
  CHECK_EQ(config_for_mac(m3).gateway, ipv4(10, 0, 2, 2));
  CHECK_EQ(config_for_mac(m3).peer, ipv4(10, 0, 2, 2));
  CHECK_EQ(net_local_ip(), cfg.ip);
  CHECK_EQ(net_peer_ip(), cfg.peer);
}

static void test_arp_reply() {
  current_test = "arp: answers requests for our address";
  reset();
  inject(PEER_MAC, ETHERTYPE_ARP,
         make_arp(1, PEER_MAC, cfg.peer, MAC_BROADCAST, cfg.ip),
         MAC_BROADCAST);
  CHECK_EQ(sent.size(), 1u);
  if (sent.size() == 1) {
    const Frame &f = sent[0];
    CHECK(mac_is(f.dst, PEER_MAC)); // unicast back
    CHECK_EQ(f.type, ETHERTYPE_ARP);
    CHECK_EQ(f.payload.size(), 28u);
    CHECK_EQ(rd16(f.payload, 0), 1);
    CHECK_EQ(rd16(f.payload, 2), 0x0800);
    CHECK_EQ(rd16(f.payload, 6), 2); // reply
    CHECK(mac_is(&f.payload[8], my_mac));
    CHECK_EQ(rd32(f.payload, 14), cfg.ip);
    CHECK(mac_is(&f.payload[18], PEER_MAC));
    CHECK_EQ(rd32(f.payload, 24), cfg.peer);
  }
  // and it learned the asker
  uint8_t mac[6];
  CHECK(arp_lookup(cfg.peer, mac));
  CHECK(mac_is(mac, PEER_MAC));
}

static void test_arp_not_for_us() {
  current_test = "arp: ignores requests for other addresses";
  reset();
  const uint32_t other = cfg.ip + 50;
  inject(OTHER_MAC, ETHERTYPE_ARP,
         make_arp(1, OTHER_MAC, other, MAC_BROADCAST, cfg.peer),
         MAC_BROADCAST);
  CHECK_EQ(sent.size(), 0u);
  uint8_t mac[6];
  CHECK(!arp_lookup(other, mac)); // not ours to remember
  // malformed: wrong hardware type, too short
  Bytes bad = make_arp(1, PEER_MAC, cfg.peer, MAC_BROADCAST, cfg.ip);
  bad[1] = 6;
  inject(PEER_MAC, ETHERTYPE_ARP, bad);
  arp_receive(make_arp(1, PEER_MAC, cfg.peer, MAC_BROADCAST, cfg.ip).data(),
              20);
  CHECK_EQ(sent.size(), 0u);
  // a probe (sender 0.0.0.0): nothing to learn, nobody to answer
  inject(PEER_MAC, ETHERTYPE_ARP,
         make_arp(1, PEER_MAC, 0, MAC_BROADCAST, cfg.ip));
  CHECK_EQ(sent.size(), 0u);
  CHECK(!arp_lookup(0, mac));
}

static void test_udp_send_resolves() {
  current_test = "udp_send: ARP first, then the datagram";
  reset();
  const std::string msg = "1 HELLO";
  CHECK_EQ(udp_send(GAME_PORT, cfg.peer, GAME_PORT, msg.data(),
                    uint16_t(msg.size())),
           int(msg.size()));
  // only a broadcast request so far
  CHECK_EQ(sent.size(), 1u);
  if (!sent.empty()) {
    const Frame &f = sent[0];
    CHECK(mac_is(f.dst, MAC_BROADCAST));
    CHECK_EQ(f.type, ETHERTYPE_ARP);
    CHECK_EQ(rd16(f.payload, 6), 1);
    CHECK(mac_is(&f.payload[8], my_mac));
    CHECK_EQ(rd32(f.payload, 14), cfg.ip);
    CHECK_EQ(rd32(f.payload, 24), cfg.peer);
  }
  sent.clear();
  // the reply sends the waiting datagram
  inject(PEER_MAC, ETHERTYPE_ARP,
         make_arp(2, PEER_MAC, cfg.peer, my_mac, cfg.ip));
  CHECK_EQ(sent.size(), 1u);
  if (!sent.empty()) {
    CHECK(mac_is(sent[0].dst, PEER_MAC));
    CHECK_EQ(sent[0].type, ETHERTYPE_IPV4);
    check_udp(sent[0].payload, cfg.ip, cfg.peer, GAME_PORT, GAME_PORT, msg);
  }
  sent.clear();
  // now it's known: straight out, no ARP
  const std::string msg2 = "2 FIRE B 7";
  udp_send(5000, cfg.peer, GAME_PORT, msg2.data(), uint16_t(msg2.size()));
  CHECK_EQ(sent.size(), 1u);
  if (!sent.empty()) {
    CHECK(mac_is(sent[0].dst, PEER_MAC));
    check_udp(sent[0].payload, cfg.ip, cfg.peer, 5000, GAME_PORT, msg2);
  }
}

static void test_arp_queue() {
  current_test = "arp: queue order, request pacing, queue full";
  reset();
  // three datagrams while unresolved: one request (they're 50 ms apart)
  for (int i = 0; i < 3; i++) {
    const std::string m = std::to_string(i);
    CHECK_EQ(udp_send(1, cfg.peer, 2, m.data(), 1), 1);
    clock_ms += 50;
  }
  CHECK_EQ(sent.size(), 1u);
  // 200 ms after the first request: asks again
  clock_ms += 100;
  CHECK_EQ(udp_send(1, cfg.peer, 2, "3", 1), 1);
  CHECK_EQ(sent.size(), 2u);
  CHECK_EQ(sent.back().type, ETHERTYPE_ARP);
  sent.clear();
  // the reply releases all four, oldest first
  inject(PEER_MAC, ETHERTYPE_ARP,
         make_arp(2, PEER_MAC, cfg.peer, my_mac, cfg.ip));
  CHECK_EQ(sent.size(), 4u);
  for (size_t i = 0; i < sent.size(); i++) {
    check_udp(sent[i].payload, cfg.ip, cfg.peer, 1, 2, std::to_string(i));
  }

  // a host that never answers: 8 fit, the 9th doesn't
  reset();
  const uint32_t silent = cfg.ip + 77;
  for (int i = 0; i < 8; i++) {
    CHECK_EQ(udp_send(1, silent, 2, "x", 1), 1);
  }
  CHECK_EQ(udp_send(1, silent, 2, "x", 1), K_ENOBUFS);
  // ... until they're stale (3 s), then they make room
  clock_ms += 3001;
  CHECK_EQ(udp_send(1, silent, 2, "y", 1), 1);
}

static void test_udp_receive() {
  current_test = "udp: delivery";
  reset();
  // a 1-byte datagram: the frame is padded, the stack must trim it
  inject(PEER_MAC, ETHERTYPE_IPV4,
         make_udp(cfg.peer, cfg.ip, 4391, GAME_PORT, "Z"));
  CHECK_EQ(delivered.size(), 1u);
  if (!delivered.empty()) {
    CHECK_EQ(delivered[0].dst_port, GAME_PORT); // host order
    CHECK_EQ(delivered[0].src_port, 4391);
    CHECK_EQ(delivered[0].src_ip, cfg.peer);
    CHECK(delivered[0].data == "Z");
  }
  // an empty one
  inject(PEER_MAC, ETHERTYPE_IPV4, make_udp(cfg.peer, cfg.ip, 1, 2, ""));
  CHECK_EQ(delivered.size(), 2u);
  if (delivered.size() == 2) {
    CHECK(delivered[1].data.empty());
  }
  // no checksum (0) is allowed in IPv4
  inject(PEER_MAC, ETHERTYPE_IPV4,
         make_udp(cfg.peer, cfg.ip, 1, 2, "no checksum", false));
  CHECK_EQ(delivered.size(), 3u);
  // broadcast
  inject(PEER_MAC, ETHERTYPE_IPV4,
         make_udp(cfg.peer, IP_BROADCAST, 1, 2, "everyone"), MAC_BROADCAST);
  CHECK_EQ(delivered.size(), 4u);
  // the biggest that fits
  const std::string big(UDP_MAX_PAYLOAD, 'b');
  inject(PEER_MAC, ETHERTYPE_IPV4, make_udp(cfg.peer, cfg.ip, 1, 2, big));
  CHECK_EQ(delivered.size(), 5u);
  if (delivered.size() == 5) {
    CHECK_EQ(delivered[4].data.size(), size_t(UDP_MAX_PAYLOAD));
  }
  CHECK_EQ(sent.size(), 0u); // UDP never answers by itself
}

static void test_ip_drops() {
  current_test = "ip/udp: what gets dropped";
  reset();
  const Bytes good = make_udp(cfg.peer, cfg.ip, 1, 2, "hello");

  Bytes b = good;
  b[10] ^= 1; // IP checksum
  inject(PEER_MAC, ETHERTYPE_IPV4, b);

  b = good;
  b[20 + 6] ^= 1; // UDP checksum
  inject(PEER_MAC, ETHERTYPE_IPV4, b);

  b = good;
  b[30] ^= 0x20; // a data byte (UDP checksum no longer matches)
  inject(PEER_MAC, ETHERTYPE_IPV4, b);

  inject(PEER_MAC, ETHERTYPE_IPV4,
         make_udp(cfg.peer, cfg.ip + 1, 1, 2, "not ours"));
  inject(PEER_MAC, ETHERTYPE_IPV4,
         make_udp(cfg.peer, ipv4(127, 0, 0, 1), 1, 2, "loopback from the wire"));

  // fragments: more-fragments set, and a nonzero offset
  Bytes u(8 + 4, 0);
  wr16(u, 0, 1);
  wr16(u, 2, 2);
  wr16(u, 4, 12);
  inject(PEER_MAC, ETHERTYPE_IPV4, make_ip(cfg.peer, cfg.ip, 17, u, 0x2000));
  inject(PEER_MAC, ETHERTYPE_IPV4, make_ip(cfg.peer, cfg.ip, 17, u, 0x0001));

  // truncated: total length says more than arrived
  b = good;
  ip_receive(b.data(), uint16_t(b.size() - 1));

  // IHL < 5, and IPv6
  b = good;
  b[0] = 0x44;
  inject(PEER_MAC, ETHERTYPE_IPV4, b);
  b = good;
  b[0] = 0x65;
  inject(PEER_MAC, ETHERTYPE_IPV4, b);

  // UDP length longer than the IP payload
  b = good;
  wr16(b, 24, uint16_t(rd16(b, 24) + 10));
  inject(PEER_MAC, ETHERTYPE_IPV4, b);

  // too short to be anything
  ip_receive(good.data(), 10);

  // a protocol we don't speak (TCP)
  inject(PEER_MAC, ETHERTYPE_IPV4, make_ip(cfg.peer, cfg.ip, 6, Bytes(20, 0)));

  CHECK_EQ(delivered.size(), 0u);
  CHECK_EQ(sent.size(), 0u);

  // and after all that, a good one still gets through
  inject(PEER_MAC, ETHERTYPE_IPV4, good);
  CHECK_EQ(delivered.size(), 1u);
}

static void test_ip_options() {
  current_test = "ip: header with options";
  reset();
  // IHL 6: 4 bytes of options (NOPs) between the header and UDP
  Bytes u = make_udp(cfg.peer, cfg.ip, 7, 8, "opts");
  Bytes p(u.size() + 4);
  std::copy(u.begin(), u.begin() + 20, p.begin());
  p[0] = 0x46;
  p[20] = p[21] = p[22] = p[23] = 1; // NOP
  std::copy(u.begin() + 20, u.end(), p.begin() + 24);
  wr16(p, 2, uint16_t(p.size()));
  wr16(p, 10, 0);
  wr16(p, 10, ref_checksum(p, 0, 24));
  inject(PEER_MAC, ETHERTYPE_IPV4, p);
  CHECK_EQ(delivered.size(), 1u);
  if (!delivered.empty()) {
    CHECK(delivered[0].data == "opts");
  }
}

static void test_icmp_echo() {
  current_test = "icmp: echo reply";
  reset();
  learn_peer();
  const std::string data = "abcdefghijklmnopqrstuvwxyz0123456789!"; // odd size
  inject(PEER_MAC, ETHERTYPE_IPV4,
         make_icmp(cfg.peer, cfg.ip, 8, 0xbeef, 7, data));
  CHECK_EQ(sent.size(), 1u);
  if (!sent.empty()) {
    const Bytes &p = sent[0].payload;
    CHECK(mac_is(sent[0].dst, PEER_MAC));
    const size_t at = check_ip(p, cfg.ip, cfg.peer, 1);
    CHECK_EQ(p[at], 0); // echo reply
    CHECK_EQ(p[at + 1], 0);
    CHECK_EQ(rd16(p, at + 4), 0xbeef);
    CHECK_EQ(rd16(p, at + 6), 7);
    CHECK(std::string(p.begin() + long(at) + 8, p.end()) == data);
    CHECK_EQ(ref_checksum(p, at, p.size() - at), 0);
  }
  sent.clear();

  // a bad checksum, or sent to the broadcast address: no reply
  Bytes b = make_icmp(cfg.peer, cfg.ip, 8, 1, 1, "x");
  b[22] ^= 0xff;
  inject(PEER_MAC, ETHERTYPE_IPV4, b);
  inject(PEER_MAC, ETHERTYPE_IPV4,
         make_icmp(cfg.peer, IP_BROADCAST, 8, 1, 1, "x"), MAC_BROADCAST);
  // other types: nothing
  inject(PEER_MAC, ETHERTYPE_IPV4, make_icmp(cfg.peer, cfg.ip, 13, 1, 1, "x"));
  CHECK_EQ(sent.size(), 0u);

  // an echo reply goes to the ping test
  inject(PEER_MAC, ETHERTYPE_IPV4,
         make_icmp(cfg.peer, cfg.ip, 0, 0x4390, 3, "pong"));
  CHECK_EQ(pongs.size(), 1u);
  if (!pongs.empty()) {
    CHECK_EQ(pongs[0].src, cfg.peer);
    CHECK_EQ(pongs[0].id, 0x4390);
    CHECK_EQ(pongs[0].seq, 3);
  }
}

static void test_ping_request() {
  current_test = "icmp: echo request";
  reset();
  learn_peer();
  CHECK_EQ(icmp_echo_request(cfg.peer, 0x4390, 5, 56), 0);
  CHECK_EQ(sent.size(), 1u);
  if (!sent.empty()) {
    const Bytes &p = sent[0].payload;
    const size_t at = check_ip(p, cfg.ip, cfg.peer, 1);
    CHECK_EQ(p.size(), 20u + 8u + 56u);
    CHECK_EQ(p[at], 8);
    CHECK_EQ(rd16(p, at + 4), 0x4390);
    CHECK_EQ(rd16(p, at + 6), 5);
    CHECK_EQ(ref_checksum(p, at, p.size() - at), 0);
  }
}

static void test_loopback() {
  current_test = "loopback";
  reset();
  CHECK_EQ(udp_send(1111, cfg.ip, 2222, "to me", 5), 5);
  CHECK_EQ(udp_send(3333, ipv4(127, 0, 0, 1), 4444, "localhost", 9), 9);
  CHECK_EQ(sent.size(), 0u);     // never reaches the card
  CHECK_EQ(delivered.size(), 0u); // not from inside udp_send
  CHECK_EQ(looped.size(), 2u);
  run_loopback();
  CHECK_EQ(delivered.size(), 2u);
  if (delivered.size() == 2) {
    CHECK_EQ(delivered[0].dst_port, 2222);
    CHECK_EQ(delivered[0].src_port, 1111);
    CHECK_EQ(delivered[0].src_ip, cfg.ip);
    CHECK(delivered[0].data == "to me");
    CHECK_EQ(delivered[1].dst_port, 4444);
    CHECK_EQ(delivered[1].src_ip, ipv4(127, 0, 0, 1));
    CHECK(delivered[1].data == "localhost");
  }
  // pinging ourselves works too
  CHECK_EQ(icmp_echo_request(cfg.ip, 9, 9, 8), 0);
  run_loopback(); // the request comes in, the reply goes out (looped)
  run_loopback(); // the reply comes in
  CHECK_EQ(pongs.size(), 1u);
}

static void test_limits() {
  current_test = "udp_send: size and routes";
  reset();
  learn_peer();
  const std::string big(UDP_MAX_PAYLOAD, 'q');
  CHECK_EQ(udp_send(1, cfg.peer, 2, big.data(), uint16_t(big.size())),
           int(big.size()));
  CHECK_EQ(sent.size(), 1u);
  if (!sent.empty()) {
    CHECK_EQ(sent[0].payload.size(), size_t(ETH_MTU)); // exactly the MTU
  }
  const std::string too_big(UDP_MAX_PAYLOAD + 1, 'q');
  CHECK_EQ(udp_send(1, cfg.peer, 2, too_big.data(), uint16_t(too_big.size())),
           K_EMSGSIZE);
  // the driver's error comes back
  eth_result = K_ENOBUFS;
  CHECK_EQ(udp_send(1, cfg.peer, 2, "x", 1), K_ENOBUFS);
  eth_result = 0;
  // broadcast: no ARP
  sent.clear();
  CHECK_EQ(udp_send(1, IP_BROADCAST, 2, "all", 3), 3);
  CHECK_EQ(sent.size(), 1u);
  if (!sent.empty()) {
    CHECK(mac_is(sent[0].dst, MAC_BROADCAST));
    check_udp(sent[0].payload, cfg.ip, IP_BROADCAST, 1, 2, "all");
  }
}

static void test_ip_id() {
  current_test = "ip: identification changes";
  reset();
  learn_peer();
  udp_send(1, cfg.peer, 2, "a", 1);
  udp_send(1, cfg.peer, 2, "b", 1);
  CHECK_EQ(sent.size(), 2u);
  if (sent.size() == 2) {
    CHECK(rd16(sent[0].payload, 4) != rd16(sent[1].payload, 4));
  }
}

static void test_routes_vm() {
  current_test = "routes (two VMs: no gateway)";
  reset();
  CHECK_EQ(udp_send(1, ipv4(8, 8, 8, 8), 53, "x", 1),
           K_ENETUNREACH);
  CHECK_EQ(sent.size(), 0u);
}

static void test_routes_slirp() {
  current_test = "routes (user networking: via 10.0.2.2)";
  reset();
  const uint8_t gw_mac[6] = {0x52, 0x55, 0x0a, 0x00, 0x02, 0x02};
  CHECK_EQ(udp_send(1, ipv4(8, 8, 8, 8), 53, "x", 1), 1);
  CHECK_EQ(sent.size(), 1u); // ARP for the gateway, not 8.8.8.8
  if (!sent.empty()) {
    CHECK_EQ(rd32(sent[0].payload, 24), ipv4(10, 0, 2, 2));
  }
  sent.clear();
  inject(gw_mac, ETHERTYPE_ARP,
         make_arp(2, gw_mac, ipv4(10, 0, 2, 2), my_mac, cfg.ip));
  CHECK_EQ(sent.size(), 1u);
  if (!sent.empty()) {
    CHECK(mac_is(sent[0].dst, gw_mac));
    check_udp(sent[0].payload, cfg.ip, ipv4(8, 8, 8, 8), 1, 53, "x");
  }
}

int main(int argc, char **argv) {
  const std::string mode = argc > 1 ? argv[1] : "vm1";
  if (mode == "vm1") {
    my_mac[5] = 0x01;
  } else if (mode == "vm2") {
    my_mac[5] = 0x02;
    PEER_MAC[5] = 0x01;
  } else if (mode == "slirp") {
    my_mac[5] = 0x56;
  } else {
    std::fprintf(stderr, "usage: %s <vm1|vm2|slirp> [pcap prefix]\n",
                 argv[0]);
    return 2;
  }
  if (argc > 2) {
    pcap_sent = pcap_open(std::string(argv[2]) + "-sent.pcap");
    pcap_all = pcap_open(std::string(argv[2]) + "-all.pcap");
  }
  net_local_ip(); // configures (prints the addresses)
  cfg = config();

  test_checksum();
  test_byte_order();
  test_config();
  test_arp_reply();
  test_arp_not_for_us();
  test_udp_send_resolves();
  test_arp_queue();
  test_udp_receive();
  test_ip_drops();
  test_ip_options();
  test_icmp_echo();
  test_ping_request();
  test_loopback();
  test_limits();
  test_ip_id();
  if (cfg.gateway == 0) {
    test_routes_vm();
  } else {
    test_routes_slirp();
  }

  for (FILE *f : {pcap_sent, pcap_all}) {
    if (f != nullptr) {
      std::fclose(f);
    }
  }
  print_stats();
  std::printf("%s: %d checks, %d failed\n", mode.c_str(), checks, failures);
  return failures == 0 ? 0 : 1;
}
