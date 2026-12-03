// Weak placeholders for the functions Part 1 (driver) provides, so the
// kernel links while the driver isn't merged yet. A real definition anywhere
// in the kernel replaces the one here.
//
// Delete each one once its real version lands. While a weak one is here, a
// real definition whose parameters differ from net/net.h doesn't replace it:
// in C++ that's a different function (an overload), so the kernel links and
// the stub quietly runs instead. Without the stub, that's a link error. (That
// is why there's no udp_deliver here any more: syscall/socket.cc has it.)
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
