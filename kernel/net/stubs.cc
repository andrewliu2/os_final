// Weak placeholders for the functions Part 1 (driver) and Part 3 (sockets)
// provide, so the kernel links while those parts aren't merged yet. A real
// definition anywhere in the kernel replaces the one here: no need to delete
// this file when they land.
//
// They're alone in this file on purpose: a weak function in the same file
// as its callers could get inlined into them.

#include "lib/errno.h"
#include "net/net.h"

// No card: nothing goes out (loopback still works, it never gets here).
[[gnu::weak]] int eth_send(const uint8_t[6], uint16_t, const void *,
                           uint16_t) {
  return int(Errno::ENODEV);
}

// No card: all zeros (the stack then uses its user-networking addresses).
[[gnu::weak]] const uint8_t *e1000_mac() {
  static const uint8_t none[6] = {};
  return none;
}

// No sockets: datagrams are dropped.
[[gnu::weak]] void udp_deliver(uint16_t, uint32_t, uint16_t, const void *,
                               uint16_t) {}
