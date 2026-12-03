#pragma once

// The network stack's interface between the three parts of the project:
//
//   Part 1 (driver)  --arp_receive/ip_receive-->  Part 2 (this stack)
//   Part 2           --eth_send-->                Part 1
//   Part 3 (sockets) --udp_send-->                Part 2
//   Part 2           --udp_deliver-->             Part 3
//
// Conventions, everywhere in this file:
//   - IP addresses and ports are in HOST byte order: 10.0.0.1 is 0x0A000001.
//     Only the bytes on the wire are big-endian, and only Part 2 touches them.
//   - buf/len is the Ethernet PAYLOAD: no 14-byte Ethernet header, no FCS.
//   - Every function here can be called from any core. None of them blocks.
//   - Until Part 1 and Part 3 are linked in, net/stubs.cc provides weak
//     placeholders for the functions they own, so the kernel still links.

#include <cstdint>

constexpr uint16_t ETHERTYPE_IPV4 = 0x0800;
constexpr uint16_t ETHERTYPE_ARP = 0x0806;

// Largest Ethernet payload (the MTU), and the largest UDP payload that fits
// in one unfragmented IPv4 packet: 1500 - 20 (IPv4) - 8 (UDP).
constexpr uint16_t ETH_MTU = 1500;
constexpr uint16_t UDP_MAX_PAYLOAD = ETH_MTU - 20 - 8;

// The game's UDP port.
constexpr uint16_t GAME_PORT = 4390;

////////////////////////////////////////////////////////////////////////////
// Provided by Part 1 (the e1000 driver)
////////////////////////////////////////////////////////////////////////////

// Sends one Ethernet frame: the driver adds the header (dst_mac, its own MAC,
// ethertype in host order) and pads short frames to the 60-byte minimum.
// Returns 0 if the frame was queued, a negative errno if not.
int eth_send(const uint8_t dst_mac[6], uint16_t ethertype, const void *buf,
             uint16_t len);

// The card's MAC address (6 bytes), valid once the driver is up.
const uint8_t *e1000_mac();

////////////////////////////////////////////////////////////////////////////
// Provided by Part 2 (this stack), called by Part 1
////////////////////////////////////////////////////////////////////////////

// The driver's receive task calls these for each frame, by EtherType:
// 0x0806 -> arp_receive, 0x0800 -> ip_receive. buf is the payload after the
// Ethernet header and may include the padding of a short frame. The stack
// copies what it keeps: buf can be reused as soon as the call returns.
void arp_receive(const void *buf, uint16_t len);
void ip_receive(const void *buf, uint16_t len);

// Call once the card is up (e1000_mac() is valid). It picks the IP address
// and prints it; safe to call more than once. The stack also does this on
// first use, so forgetting it isn't fatal.
//
// Built with -DNET_PING_AT_BOOT=n (e.g. UTCS_OPTS="-O3 -DNET_PING_AT_BOOT=10"
// after a make clean), it also starts net_ping_test(net_peer_ip(), n).
void net_init();

// Pings dst_ip count times (at most 64) from a background task and prints
// each round trip and a min/avg/max summary to the debug console. It first
// waits (up to a minute) for dst_ip to answer at all, so the other VM can
// still be booting, and the timed pings don't include the ARP lookup.
void net_ping_test(uint32_t dst_ip, int count);

////////////////////////////////////////////////////////////////////////////
// Provided by Part 2 (this stack), called by Part 3
////////////////////////////////////////////////////////////////////////////

// Sends one UDP datagram of len bytes (at most UDP_MAX_PAYLOAD).
// Returns len if it was sent or queued, or a negative errno:
//   EMSGSIZE      len > UDP_MAX_PAYLOAD
//   ENETUNREACH   no route to dst_ip (not on our subnet, and no gateway)
//   ENOBUFS       the queue of packets waiting for ARP is full
//   (anything eth_send returns)
// Like Linux, a datagram to a MAC address we don't know yet waits for the
// ARP reply; if that reply never comes, the datagram is silently lost (the
// game's resends cover that). A datagram to our own address or 127.x.x.x is
// looped back: udp_deliver gets it later, from its own task, never from
// inside this call (so holding a socket lock across udp_send is safe).
int udp_send(uint16_t src_port, uint32_t dst_ip, uint16_t dst_port,
             const void *buf, uint16_t len);

// Our IP address, and the other player's (from the MAC; see net/ip.cc).
uint32_t net_local_ip();
uint32_t net_peer_ip();

////////////////////////////////////////////////////////////////////////////
// Provided by Part 3 (sockets), called by Part 2
////////////////////////////////////////////////////////////////////////////

// One datagram arrived for dst_port. Called from the driver's receive task
// (or the loopback task). buf is only valid during the call: copy it.
void udp_deliver(uint16_t dst_port, uint32_t src_ip, uint16_t src_port,
                 const void *buf, uint16_t len);
