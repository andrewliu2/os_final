// The kernel's side of the stack's hooks (net/stack.h): time, loopback and
// the ping test. These need the scheduler, which the host tests don't have,
// so they live apart from the protocol code.

#include "arch/machine.h"
#include "arch/pit.h"
#include "lib/print.h"
#include "net/stack.h"
#include "sched/async.h"

#ifndef NET_PING_AT_BOOT
#define NET_PING_AT_BOOT 0
#endif

namespace net {

uint64_t now_ms() {
  const uint64_t hz = Pit::jiffies_per_second;
  return hz == 0 ? 0 : Pit::jiffies.get() * 1000 / hz;
}

namespace {

// Delivers a looped-back packet from a task of its own, so udp_send never
// calls udp_deliver from inside itself (the caller may hold socket locks).
async<void> deliver_later(uint8_t *packet, uint16_t len) {
  ip_loopback_input(packet, len);
  delete[] packet;
  co_return;
}

////////////////////////////////////////////////////////////////////////////
// The ping test
////////////////////////////////////////////////////////////////////////////

constexpr int MAX_PINGS = 64;
constexpr uint16_t PING_ID = 0x4390;   // timed pings
constexpr uint16_t WARMUP_ID = 0x4391; // "are you there yet?" pings
constexpr uint16_t PAYLOAD = 56;       // like ping's default
constexpr uint64_t INTERVAL_MS = 200;  // between timed pings
constexpr uint64_t TIMEOUT_MS = 1000;  // a reply later than this is lost
constexpr uint64_t WARMUP_MS = 60000;  // how long to wait for the peer

// One test at a time; never freed, so a late reply can't touch freed memory.
struct PingState {
  bool running = false; // (lock)
  uint32_t dst = 0;
  bool warm = false;              // a warm-up ping came back (atomic)
  uint64_t reply_tsc[MAX_PINGS];  // 0 until seq's reply arrives (atomic)
} ping;
SpinLock ping_lock{};

// Waits about ms milliseconds, letting everything else run.
sync<void> sleep_ms(uint64_t ms) {
  const uint64_t start = now_ms();
  while (now_ms() - start < ms) {
    co_await yield();
  }
}

// "1.234" (milliseconds, 3 decimals) for ns nanoseconds.
void format_ms(char *out, uint64_t ns) {
  const uint64_t us = ns / 1000;
  uint64_t whole = us / 1000;
  const uint64_t frac = us % 1000;
  char digits[24];
  int n = 0;
  do {
    digits[n++] = char('0' + whole % 10);
    whole /= 10;
  } while (whole != 0);
  int i = 0;
  while (n > 0) {
    out[i++] = digits[--n];
  }
  out[i++] = '.';
  out[i++] = char('0' + frac / 100);
  out[i++] = char('0' + (frac / 10) % 10);
  out[i++] = char('0' + frac % 10);
  out[i] = 0;
}

async<void> ping_task(uint32_t dst, int count) {
  KPRINT("ping: waiting for ");
  print_ip(dst);
  KPRINT(" to answer\n");

  // 1. Warm up: until dst answers once (it may still be booting, and the
  //    first ping also pays for the ARP lookup).
  const uint64_t warmup_start = now_ms();
  uint16_t warm_seq = 0;
  while (!__atomic_load_n(&ping.warm, __ATOMIC_ACQUIRE)) {
    if (now_ms() - warmup_start > WARMUP_MS) {
      KPRINT("ping: no answer, giving up\n");
      {
        LockGuard g{ping_lock};
        ping.running = false;
      }
      co_return;
    }
    icmp_echo_request(dst, WARMUP_ID, ++warm_seq, PAYLOAD);
    co_await sleep_ms(500);
  }

  // 2. The timed pings, one at a time. The TSC times each round trip; the
  //    APIC timer's milliseconds, over the whole run, say how fast it ticks.
  uint64_t sent_tsc[MAX_PINGS] = {};
  const uint64_t start_tsc = rdtsc();
  const uint64_t start_ms = now_ms();
  for (int i = 0; i < count; i++) {
    const uint64_t sent_ms = now_ms();
    sent_tsc[i] = rdtsc();
    icmp_echo_request(dst, PING_ID, uint16_t(i + 1), PAYLOAD);
    while (__atomic_load_n(&ping.reply_tsc[i], __ATOMIC_ACQUIRE) == 0 &&
           now_ms() - sent_ms < TIMEOUT_MS) {
      co_await yield();
    }
    const uint64_t spent = now_ms() - sent_ms;
    if (spent < INTERVAL_MS) {
      co_await sleep_ms(INTERVAL_MS - spent);
    }
  }
  const uint64_t elapsed_ms = now_ms() - start_ms;
  const uint64_t tsc_per_ms =
      elapsed_ms == 0 ? 1 : (rdtsc() - start_tsc) / elapsed_ms;

  // 3. The results
  int received = 0;
  uint64_t min = UINT64_MAX, max = 0, total = 0;
  char text[32];
  for (int i = 0; i < count; i++) {
    const uint64_t reply = __atomic_load_n(&ping.reply_tsc[i], __ATOMIC_ACQUIRE);
    if (reply == 0) {
      KPRINT("ping: seq=? lost\n", Dec(i + 1));
      continue;
    }
    const uint64_t ns = (reply - sent_tsc[i]) * 1000000 / tsc_per_ms;
    format_ms(text, ns);
    KPRINT("ping: seq=? time=? ms\n", Dec(i + 1), (const char *)text);
    received++;
    total += ns;
    min = ns < min ? ns : min;
    max = ns > max ? ns : max;
  }
  KPRINT("ping: ? sent, ? received\n", Dec(count), Dec(received));
  if (received > 0) {
    char a[32], b[32], c[32];
    format_ms(a, min);
    format_ms(b, total / uint64_t(received));
    format_ms(c, max);
    KPRINT("ping: min/avg/max = ?/?/? ms\n", (const char *)a,
           (const char *)b, (const char *)c);
  }
  print_stats();

  {
    LockGuard g{ping_lock};
    ping.running = false;
  }
  co_return;
}

} // namespace

void loopback(const uint8_t *packet, uint16_t len) {
  auto *copy = new uint8_t[len];
  copy_bytes(copy, packet, len);
  deliver_later(copy, len);
}

void ping_reply(uint32_t src, uint16_t id, uint16_t seq) {
  const uint64_t now = rdtsc();
  if (src != __atomic_load_n(&ping.dst, __ATOMIC_ACQUIRE)) {
    return;
  }
  if (id == WARMUP_ID) {
    __atomic_store_n(&ping.warm, true, __ATOMIC_RELEASE);
  } else if (id == PING_ID && seq >= 1 && seq <= MAX_PINGS) {
    // the first reply counts (a duplicate doesn't move it)
    uint64_t none = 0;
    __atomic_compare_exchange_n(&ping.reply_tsc[seq - 1], &none, now, false,
                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  }
}

} // namespace net

void net_init() {
  (void)net::config();
  if constexpr (NET_PING_AT_BOOT > 0) {
    net_ping_test(net_peer_ip(), NET_PING_AT_BOOT);
  }
}

void net_ping_test(uint32_t dst_ip, int count) {
  using namespace net;
  if (count < 1) {
    return;
  }
  if (count > MAX_PINGS) {
    count = MAX_PINGS;
  }
  {
    LockGuard g{ping_lock};
    if (ping.running) {
      KPRINT("ping: a test is already running\n");
      return;
    }
    ping.running = true;
    __atomic_store_n(&ping.warm, false, __ATOMIC_RELEASE);
    for (auto &t : ping.reply_tsc) {
      __atomic_store_n(&t, uint64_t(0), __ATOMIC_RELEASE);
    }
    __atomic_store_n(&ping.dst, dst_ip, __ATOMIC_RELEASE);
  }
  ping_task(dst_ip, count);
}
