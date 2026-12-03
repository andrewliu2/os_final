#pragma once

// What the pieces of the stack (arp.cc, ip.cc, icmp.cc, udp.cc) share.
// Parts 1 and 3 use net/net.h, not this.
//
// The core files depend only on SpinLock and KPRINT. Time, loopback and the
// ping test's bookkeeping go through the hooks at the bottom: net/tasks.cc
// defines them in the kernel, and tests/net defines them on the host, where
// the same core files are compiled and tested.

#include "net/bytes.h"
#include "net/net.h"
#include <cstdint>

namespace net {

constexpr uint8_t IP_PROTO_ICMP = 1;
constexpr uint8_t IP_PROTO_UDP = 17;

constexpr uint16_t IP_HEADER = 20; // we never send options
constexpr uint16_t UDP_HEADER = 8;
constexpr uint16_t ICMP_HEADER = 8;
constexpr uint16_t ARP_PACKET = 28; // Ethernet + IPv4 ARP

// Prints what the stack does (ARP resolutions, drops) when true.
#ifndef NET_VERBOSE
#define NET_VERBOSE 0
#endif
constexpr bool VERBOSE = NET_VERBOSE != 0;

////////////////////////////////////////////////////////////////////////////
// Addressing (ip.cc)
////////////////////////////////////////////////////////////////////////////

// There's no DHCP: the MAC's last byte picks everything.
//   ..:01 -> 10.0.0.1/24, peer 10.0.0.2   (two VMs, socket netdev)
//   ..:02 -> 10.0.0.2/24, peer 10.0.0.1
//   other -> 10.0.2.15/24, gateway and peer 10.0.2.2
//            (QEMU user networking: 10.0.2.2 is the host)
struct Config {
  uint32_t ip;
  uint32_t netmask;
  uint32_t gateway; // 0: none, only our subnet is reachable
  uint32_t peer;
};

Config config_for_mac(const uint8_t mac[6]);

// This machine's Config (from e1000_mac(), the first time it's valid).
Config config();

// The source address for a packet to dst: 127.0.0.1 for loopback.
uint32_t source_for(uint32_t dst);

// Prints ip as a.b.c.d (KPRINT).
void print_ip(uint32_t ip);

// Sends an IPv4 packet. packet has IP_HEADER bytes free at the front for
// the header, then payload_len bytes of payload; it holds at most ETH_MTU.
// Returns 0 or a negative errno.
int ip_output(uint32_t dst, uint8_t protocol, uint8_t *packet,
              uint16_t payload_len);

// A looped-back packet (see the loopback hook), back into the stack.
void ip_loopback_input(const uint8_t *packet, uint16_t len);

////////////////////////////////////////////////////////////////////////////
// ARP (arp.cc)
////////////////////////////////////////////////////////////////////////////

// Sends an IPv4 packet to next_hop's MAC: now if it's known, otherwise once
// ARP finds it (the packet waits in a small queue). Returns 0 or -errno.
int arp_output(uint32_t next_hop, const uint8_t *packet, uint16_t len);

// The MAC we know for ip, if any.
bool arp_lookup(uint32_t ip, uint8_t mac[6]);

// Broadcasts "who has ip?".
int arp_request(uint32_t ip);

// Forgets everything (tests).
void arp_reset();

////////////////////////////////////////////////////////////////////////////
// ICMP (icmp.cc) and UDP (udp.cc), called by ip.cc
////////////////////////////////////////////////////////////////////////////

void icmp_receive(uint32_t src, uint32_t dst, const uint8_t *msg,
                  uint16_t len);
void udp_receive(uint32_t src, uint32_t dst, const uint8_t *seg,
                 uint16_t len);

// Sends an echo request with payload_len bytes of payload.
int icmp_echo_request(uint32_t dst, uint16_t id, uint16_t seq,
                      uint16_t payload_len);

////////////////////////////////////////////////////////////////////////////
// Counters (for debugging and the results slide)
////////////////////////////////////////////////////////////////////////////

struct Stats {
  uint64_t arp_in, arp_out, arp_replies_sent, arp_queued, arp_queue_full;
  uint64_t ip_in, ip_out, ip_bad, ip_not_ours, ip_fragments, ip_no_route;
  uint64_t icmp_in, icmp_bad, echo_replies_sent;
  uint64_t udp_in, udp_out, udp_bad;
  uint64_t loopback;
};
extern Stats stats;

inline void count(uint64_t &counter) {
  __atomic_fetch_add(&counter, 1, __ATOMIC_RELAXED);
}

void print_stats();

////////////////////////////////////////////////////////////////////////////
// Hooks: net/tasks.cc in the kernel, the test harness on the host
////////////////////////////////////////////////////////////////////////////

// Milliseconds since boot.
uint64_t now_ms();

// Hands an IPv4 packet addressed to us back to ip_loopback_input, later,
// from a task of its own. Copies it.
void loopback(const uint8_t *packet, uint16_t len);

// An echo reply arrived (for the kernel's ping test).
void ping_reply(uint32_t src, uint16_t id, uint16_t seq);

} // namespace net
