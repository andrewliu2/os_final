// ARP (RFC 826) for IPv4 over Ethernet: who has 10.0.0.2? 10.0.0.2 is at
// 52:54:00:12:34:02.
//
// The cache maps IP addresses to MACs. An entry starts INCOMPLETE when we
// first need a MAC we don't know (we've broadcast a request) and becomes
// RESOLVED when the answer comes. Packets for an INCOMPLETE entry wait in a
// small queue and go out as soon as it resolves.
//
// Entries never expire: two VMs on a private link don't change MACs. Any
// ARP packet from a host refreshes its entry anyway.
//
// Locking: one SpinLock for the cache and the queue. eth_send is never
// called with it held: what to send is copied out first.

#include "lib/errno.h"
#include "lib/print.h"
#include "net/stack.h"
#include "sched/atomic.h"
#include "sched/spin_lock.h"

namespace net {

namespace {

constexpr uint16_t HTYPE_ETHERNET = 1;
constexpr uint16_t OP_REQUEST = 1;
constexpr uint16_t OP_REPLY = 2;

constexpr int CACHE_SIZE = 16;
constexpr int QUEUE_SIZE = 8;

// Don't broadcast a request for the same address more often than this.
constexpr uint64_t REQUEST_INTERVAL_MS = 200;
// A queued packet whose MAC hasn't shown up by then can be replaced.
constexpr uint64_t QUEUE_TIMEOUT_MS = 3000;

enum class State : uint8_t { FREE, INCOMPLETE, RESOLVED };

struct Entry {
  State state = State::FREE;
  bool asked = false; // a request has gone out
  uint32_t ip = 0;
  uint8_t mac[6] = {};
  uint64_t updated_ms = 0;      // when it was last touched (for eviction)
  uint64_t last_request_ms = 0; // when we last asked for it
};

struct Queued {
  bool used = false;
  uint32_t next_hop = 0;
  uint64_t order = 0; // FIFO among packets for the same next hop
  uint64_t queued_ms = 0;
  uint16_t len = 0;
  uint8_t packet[ETH_MTU];
};

SpinLock lock{};
Entry cache[CACHE_SIZE];
Queued queue[QUEUE_SIZE];
uint64_t queue_order = 0;

// (lock held)
Entry *find(uint32_t ip) {
  for (auto &e : cache) {
    if (e.state != State::FREE && e.ip == ip) {
      return &e;
    }
  }
  return nullptr;
}

// A slot for ip: a free one, or else the least recently touched, preferring
// INCOMPLETE entries over RESOLVED ones (lock held).
Entry *make(uint32_t ip, uint64_t now) {
  Entry *victim = nullptr;
  for (auto &e : cache) {
    if (e.state == State::FREE) {
      victim = &e;
      break;
    }
    if (victim == nullptr ||
        (e.state == State::INCOMPLETE && victim->state == State::RESOLVED) ||
        (e.state == victim->state && e.updated_ms < victim->updated_ms)) {
      victim = &e;
    }
  }
  *victim = Entry{};
  victim->state = State::INCOMPLETE;
  victim->ip = ip;
  victim->updated_ms = now;
  return victim;
}

// Records ip -> mac; makes an entry only if create (lock held).
// Returns true if ip is now RESOLVED.
bool learn(uint32_t ip, const uint8_t mac[6], bool create, uint64_t now) {
  Entry *e = find(ip);
  if (e == nullptr) {
    if (!create) {
      return false;
    }
    e = make(ip, now);
  }
  if (VERBOSE && (e->state != State::RESOLVED || !mac_equal(e->mac, mac))) {
    print_ip(ip);
    KPRINT(" is at ?:?:?:?:?:?\n", mac[0], mac[1], mac[2], mac[3], mac[4],
           mac[5]);
  }
  e->state = State::RESOLVED;
  mac_copy(e->mac, mac);
  e->updated_ms = now;
  return true;
}

// Builds a 28-byte ARP packet.
void build(uint8_t *p, uint16_t op, const uint8_t sha[6], uint32_t spa,
           const uint8_t tha[6], uint32_t tpa) {
  put16(p + 0, HTYPE_ETHERNET);
  put16(p + 2, ETHERTYPE_IPV4);
  p[4] = 6; // hardware address length
  p[5] = 4; // protocol address length
  put16(p + 6, op);
  mac_copy(p + 8, sha);
  put32(p + 14, spa);
  mac_copy(p + 18, tha);
  put32(p + 24, tpa);
}

// Sends every queued packet for ip, oldest first, one at a time so only one
// packet is ever on the stack. Called without the lock.
void flush(uint32_t ip) {
  uint8_t packet[ETH_MTU];
  while (true) {
    uint8_t mac[6] = {};
    uint16_t len = 0;
    {
      LockGuard g{lock};
      const Entry *e = find(ip);
      if (e == nullptr || e->state != State::RESOLVED) {
        return;
      }
      mac_copy(mac, e->mac);
      Queued *oldest = nullptr;
      for (auto &q : queue) {
        if (q.used && q.next_hop == ip &&
            (oldest == nullptr || q.order < oldest->order)) {
          oldest = &q;
        }
      }
      if (oldest == nullptr) {
        return;
      }
      oldest->used = false;
      if (now_ms() - oldest->queued_ms > QUEUE_TIMEOUT_MS) {
        continue; // too old to matter: its sender has given up or resent
      }
      len = oldest->len;
      copy_bytes(packet, oldest->packet, len);
    }
    count(stats.ip_out);
    eth_send(mac, ETHERTYPE_IPV4, packet, len);
  }
}

} // namespace

bool arp_lookup(uint32_t ip, uint8_t mac[6]) {
  LockGuard g{lock};
  const Entry *e = find(ip);
  if (e == nullptr || e->state != State::RESOLVED) {
    return false;
  }
  mac_copy(mac, e->mac);
  return true;
}

int arp_request(uint32_t ip) {
  const Config cfg = config();
  const uint8_t zero[6] = {};
  uint8_t p[ARP_PACKET];
  build(p, OP_REQUEST, e1000_mac(), cfg.ip, zero, ip);
  count(stats.arp_out);
  return eth_send(MAC_BROADCAST, ETHERTYPE_ARP, p, sizeof(p));
}

int arp_output(uint32_t next_hop, const uint8_t *packet, uint16_t len) {
  if (len > ETH_MTU) {
    return int(Errno::EMSGSIZE);
  }
  if (next_hop == IP_BROADCAST) {
    count(stats.ip_out);
    return eth_send(MAC_BROADCAST, ETHERTYPE_IPV4, packet, len);
  }

  const uint64_t now = now_ms();
  uint8_t mac[6] = {};
  bool known = false; // send it now, to mac
  bool ask = false;   // it's queued, and a request should go out
  {
    LockGuard g{lock};
    Entry *e = find(next_hop);
    if (e != nullptr && e->state == State::RESOLVED) {
      mac_copy(mac, e->mac);
      e->updated_ms = now;
      known = true;
    } else {
      // Queue it: a free slot, or one whose packet has waited too long.
      Queued *slot = nullptr;
      for (auto &q : queue) {
        if (!q.used || now - q.queued_ms > QUEUE_TIMEOUT_MS) {
          slot = &q;
          break;
        }
      }
      if (slot == nullptr) {
        count(stats.arp_queue_full);
        return int(Errno::ENOBUFS);
      }
      slot->used = true;
      slot->next_hop = next_hop;
      slot->order = queue_order++;
      slot->queued_ms = now;
      slot->len = len;
      copy_bytes(slot->packet, packet, len);
      count(stats.arp_queued);

      if (e == nullptr) {
        e = make(next_hop, now);
      }
      // ask (again) unless we just did
      if (!e->asked || now - e->last_request_ms >= REQUEST_INTERVAL_MS) {
        e->asked = true;
        e->last_request_ms = now;
        ask = true;
      }
    }
  }
  if (known) {
    count(stats.ip_out);
    return eth_send(mac, ETHERTYPE_IPV4, packet, len);
  }
  if (ask) {
    // A lost request is fine: the next packet for next_hop asks again.
    const int r = arp_request(next_hop);
    return r < 0 ? r : 0;
  }
  return 0; // queued behind a request that's already out
}

namespace {

void input(const uint8_t *p, uint16_t len) {
  count(stats.arp_in);
  // (len can be more than 28: short frames are padded to 46 bytes)
  if (len < ARP_PACKET || get16(p + 0) != HTYPE_ETHERNET ||
      get16(p + 2) != ETHERTYPE_IPV4 || p[4] != 6 || p[5] != 4) {
    return;
  }
  const uint16_t op = get16(p + 6);
  const uint8_t *sha = p + 8;
  const uint32_t spa = get32(p + 14);
  const uint32_t tpa = get32(p + 24);
  if (op != OP_REQUEST && op != OP_REPLY) {
    return;
  }

  const Config cfg = config();
  const uint8_t *me = e1000_mac();
  // A probe (sender 0.0.0.0) or our own packet teaches us nothing.
  const bool useful = spa != 0 && !mac_equal(sha, me);
  const bool for_me = tpa == cfg.ip;

  bool resolved = false;
  if (useful) {
    // RFC 826: update the sender if we know it; add it if the packet is
    // meant for us (it's about to talk to us, we'll need its MAC).
    LockGuard g{lock};
    resolved = learn(spa, sha, for_me, now_ms());
  }

  if (op == OP_REQUEST && for_me && spa != 0) {
    uint8_t reply[ARP_PACKET];
    build(reply, OP_REPLY, me, cfg.ip, sha, spa);
    count(stats.arp_replies_sent);
    count(stats.arp_out);
    eth_send(sha, ETHERTYPE_ARP, reply, sizeof(reply));
  }

  if (resolved) {
    flush(spa);
  }
}

} // namespace

void arp_reset() {
  LockGuard g{lock};
  for (auto &e : cache) {
    e = Entry{};
  }
  for (auto &q : queue) {
    q.used = false;
  }
}

} // namespace net

void arp_receive(const void *buf, uint16_t len) {
  net::input(static_cast<const uint8_t *>(buf), len);
}
