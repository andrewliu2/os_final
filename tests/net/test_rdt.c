// Host tests for user/net/rdt.c: the state machine directly, then two ends
// over a simulated link that loses datagrams.

#include "rdt.h"

#include <stdio.h>
#include <string.h>

static int checks = 0, failures = 0;
static const char *current = "";

#define CHECK(cond)                                                            \
  do {                                                                         \
    checks++;                                                                  \
    if (!(cond)) {                                                             \
      failures++;                                                              \
      printf("  FAIL %s:%d [%s] %s\n", __FILE__, __LINE__, current, #cond);   \
    }                                                                          \
  } while (0)

static int out_is(const struct rdt *r, const char *s) {
  return r->out_len == (int)strlen(s) && memcmp(r->out, s, strlen(s)) == 0;
}

// feeds s to r; returns the result, and the ACK it produced in ack
static int feed(struct rdt *r, const char *s, char *body, char *ack) {
  int ack_len = 0;
  int what = rdt_receive(r, s, (int)strlen(s), body, RDT_MAX_MSG, ack, 24,
                         &ack_len);
  ack[ack_len] = 0;
  return what;
}

static void test_send_and_ack(void) {
  current = "send, ACK, next";
  struct rdt r;
  rdt_init(&r);
  char body[RDT_MAX_MSG], ack[32];

  CHECK(rdt_send(&r, "HELLO", 1000) == 7);
  CHECK(out_is(&r, "1 HELLO"));
  CHECK(r.waiting);
  CHECK(rdt_send(&r, "FIRE A 1", 1001) == RDT_BUSY); // stop-and-wait
  CHECK(rdt_next_timeout(&r, 1100) == 400);

  CHECK(feed(&r, "0 ACK 2", body, ack) == RDT_NOTHING); // not ours
  CHECK(r.waiting);
  CHECK(feed(&r, "0 ACK 1", body, ack) == RDT_ACKED);
  CHECK(!r.waiting);
  CHECK(feed(&r, "0 ACK 1", body, ack) == RDT_NOTHING); // a duplicate ACK
  CHECK(rdt_next_timeout(&r, 1100) == -1);
  CHECK(rdt_poll(&r, 99999) == 0); // nothing to resend

  CHECK(rdt_send(&r, "FIRE A 1", 2000) > 0);
  CHECK(out_is(&r, "2 FIRE A 1"));
  CHECK(r.stats.sent == 2 && r.stats.acked == 1);
}

static void test_resend_and_give_up(void) {
  current = "resend every 500 ms, give up after 20 tries";
  struct rdt r;
  rdt_init(&r);
  uint64_t t = 5000;
  CHECK(rdt_send(&r, "HELLO", t) > 0);
  int sends = 1;
  CHECK(rdt_poll(&r, t + 499) == 0);
  for (int i = 0; i < 100; i++) {
    t += 500;
    const int n = rdt_poll(&r, t);
    if (n == RDT_GAVE_UP) {
      break;
    }
    CHECK(n == 7);
    CHECK(out_is(&r, "1 HELLO")); // the same message, same seq
    sends++;
    CHECK(rdt_poll(&r, t + 100) == 0); // not again until 500 ms later
  }
  CHECK(sends == RDT_MAX_TRIES);
  CHECK(t == 5000 + 500 * RDT_MAX_TRIES); // gave up 500 ms after the last
  CHECK(!r.waiting);
  CHECK(r.stats.resends == RDT_MAX_TRIES - 1);
  CHECK(r.stats.gave_up == 1);
  CHECK(rdt_poll(&r, t + 5000) == 0); // only once
  // and it can send again (the game decides whether to)
  CHECK(rdt_send(&r, "QUIT", t) > 0);
  CHECK(out_is(&r, "2 QUIT"));
}

static void test_receive(void) {
  current = "receive, ACK, duplicates";
  struct rdt r;
  rdt_init(&r);
  char body[RDT_MAX_MSG], ack[32];

  CHECK(feed(&r, "1 START", body, ack) == RDT_DELIVER);
  CHECK(strcmp(body, "START") == 0);
  CHECK(strcmp(ack, "0 ACK 1") == 0);

  CHECK(feed(&r, "2 FIRE B 7", body, ack) == RDT_DELIVER);
  CHECK(strcmp(body, "FIRE B 7") == 0);
  CHECK(strcmp(ack, "0 ACK 2") == 0);

  // our ACK was lost, so it comes again: ACK again, don't deliver
  body[0] = 0;
  CHECK(feed(&r, "2 FIRE B 7", body, ack) == RDT_DUPLICATE);
  CHECK(body[0] == 0);
  CHECK(strcmp(ack, "0 ACK 2") == 0);
  CHECK(feed(&r, "1 START", body, ack) == RDT_DUPLICATE); // an old one
  CHECK(strcmp(ack, "0 ACK 1") == 0);

  // newline, CR and NULs at the end don't count
  CHECK(feed(&r, "3 RESULT B 7 SUNK destroyer\r\n", body, ack) ==
        RDT_DELIVER);
  CHECK(strcmp(body, "RESULT B 7 SUNK destroyer") == 0);

  // a jump (shouldn't happen with stop-and-wait): taken
  CHECK(feed(&r, "9 QUIT", body, ack) == RDT_DELIVER);
  CHECK(r.delivered == 9);
  CHECK(r.stats.delivered == 4 && r.stats.duplicates == 2);

  // body longer than the caller's buffer: cut, still 0-terminated
  struct rdt r2;
  rdt_init(&r2);
  int ack_len;
  char small[6];
  CHECK(rdt_receive(&r2, "1 GAMEOVER 1", 12, small, sizeof(small), ack, 24,
                    &ack_len) == RDT_DELIVER);
  CHECK(strcmp(small, "GAMEO") == 0);
}

static void test_restart(void) {
  current = "a restarted peer's HELLO";
  struct rdt r;
  rdt_init(&r);
  char body[RDT_MAX_MSG], ack[32];
  CHECK(feed(&r, "1 HELLO", body, ack) == RDT_DELIVER);
  CHECK(feed(&r, "1 HELLO", body, ack) == RDT_DUPLICATE); // just a resend
  CHECK(feed(&r, "2 FIRE A 1", body, ack) == RDT_DELIVER);
  CHECK(feed(&r, "3 FIRE A 2", body, ack) == RDT_DELIVER);
  // the peer restarted: seq 1 again, a HELLO
  CHECK(feed(&r, "1 HELLO", body, ack) == RDT_DELIVER);
  CHECK(feed(&r, "2 FIRE C 3", body, ack) == RDT_DELIVER);
  // but seq 1 that isn't a HELLO is just old
  CHECK(feed(&r, "1 FIRE A 1", body, ack) == RDT_DUPLICATE);
}

static void test_bad(void) {
  current = "malformed datagrams";
  struct rdt r;
  rdt_init(&r);
  char body[RDT_MAX_MSG], ack[32];
  const char *bad[] = {
      "",           "HELLO",        "5",           "5 ",
      "5    ",      "-1 HELLO",     "0 HELLO",     "0 ACK",
      "0 ACK x",    "0 ACK 1 2",    "x1 HELLO",    "1HELLO",
      "99999999999 HELLO",
  };
  for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    ack[0] = 'z';
    CHECK(feed(&r, bad[i], body, ack) == RDT_BAD);
    CHECK(ack[0] == 0); // nothing to send back
  }
  CHECK(r.stats.bad == sizeof(bad) / sizeof(bad[0]));
  CHECK(r.delivered == 0);
  // "ACKX" isn't "ACK": it's an ordinary message
  CHECK(feed(&r, "4 ACKX 1", body, ack) == RDT_DELIVER);
  // the biggest seq there is
  CHECK(feed(&r, "4294967295 HELLO", body, ack) == RDT_DELIVER);
  CHECK(strcmp(ack, "0 ACK 4294967295") == 0);
}

static void test_too_long(void) {
  current = "too long";
  struct rdt r;
  rdt_init(&r);
  char msg[RDT_MAX_MSG + 10];
  memset(msg, 'x', sizeof(msg) - 1);
  msg[sizeof(msg) - 1] = 0;
  CHECK(rdt_send(&r, msg, 0) == RDT_TOO_LONG);
  CHECK(!r.waiting);
  msg[RDT_MAX_MSG - 2] = 0; // "1 " + 198 = 200: just fits
  CHECK(rdt_send(&r, msg, 0) == RDT_MAX_MSG);
}

////////////////////////////////////////////////////////////////////////////
// Two ends over a lossy link, simulated time
////////////////////////////////////////////////////////////////////////////

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static double uniform(void) {
  rng ^= rng << 13;
  rng ^= rng >> 7;
  rng ^= rng << 17;
  return (double)(rng >> 11) / (double)(1ull << 53);
}

#define MAX_IN_FLIGHT 64
struct datagram {
  uint64_t arrives;
  int to; // 0 or 1
  int len;
  char data[RDT_MAX_MSG];
};
static struct datagram link[MAX_IN_FLIGHT];
static int in_flight = 0;
static double loss = 0;
static int latency_ms = 1;
static int lost = 0, carried = 0;

static void transmit(int to, const char *data, int len, uint64_t now) {
  carried++;
  if (uniform() < loss || in_flight == MAX_IN_FLIGHT) {
    lost++;
    return;
  }
  struct datagram *d = &link[in_flight++];
  d->arrives = now + (uint64_t)latency_ms;
  d->to = to;
  d->len = len;
  memcpy(d->data, data, (size_t)len);
}

// Both ends send `messages` messages each, alternating turns like the game
// (a side sends its next one once it has received the other's). Checks
// every message arrives once, in order.
static void simulate(double loss_rate, int messages, const char *name) {
  current = name;
  loss = loss_rate;
  in_flight = 0;
  lost = carried = 0;
  struct rdt end[2];
  rdt_init(&end[0]);
  rdt_init(&end[1]);
  int sent[2] = {0, 0}, got[2] = {0, 0};
  int ok = 1;
  uint64_t now = 0;
  int gave_up = 0;

  while ((got[0] < messages || got[1] < messages) && now < 10000000) {
    // Turns, like the game: 0 sends its k-th message once it has k of 1's,
    // and 1 answers once it has k + 1 of 0's.
    for (int e = 0; e < 2; e++) {
      if (sent[e] < messages && !end[e].waiting &&
          got[e] == sent[e] + (e == 1 ? 1 : 0)) {
        char msg[32];
        snprintf(msg, sizeof(msg), "FIRE %d %d", e, sent[e]);
        const int n = rdt_send(&end[e], msg, now);
        if (n > 0) {
          transmit(1 - e, end[e].out, n, now);
          sent[e]++;
        }
      }
    }
    // deliveries due now
    for (int i = 0; i < in_flight; i++) {
      if (link[i].arrives > now) {
        continue;
      }
      struct datagram d = link[i];
      link[i] = link[--in_flight];
      i--;
      char body[RDT_MAX_MSG], ack[32];
      int ack_len = 0;
      const int what = rdt_receive(&end[d.to], d.data, d.len, body,
                                   sizeof(body), ack, sizeof(ack), &ack_len);
      if (ack_len > 0) {
        transmit(1 - d.to, ack, ack_len, now);
      }
      if (what == RDT_DELIVER) {
        char want[32];
        snprintf(want, sizeof(want), "FIRE %d %d", 1 - d.to, got[d.to]);
        if (strcmp(body, want) != 0) {
          printf("  [%s] got \"%s\", wanted \"%s\"\n", name, body, want);
          ok = 0;
        }
        got[d.to]++;
      }
    }
    // timers
    for (int e = 0; e < 2; e++) {
      const int n = rdt_poll(&end[e], now);
      if (n > 0) {
        transmit(1 - e, end[e].out, n, now);
      } else if (n == RDT_GAVE_UP) {
        gave_up++;
      }
    }
    now++;
  }
  const uint32_t resends = end[0].stats.resends + end[1].stats.resends;
  printf("  %s: %d+%d messages in %.1f s simulated, %d/%d datagrams lost, "
         "%u resends (%.2f per message), %u duplicates\n",
         name, messages, messages, (double)now / 1000, lost, carried,
         resends, (double)resends / (2.0 * messages),
         end[0].stats.duplicates + end[1].stats.duplicates);
  CHECK(ok);
  CHECK(got[0] == messages && got[1] == messages);
  CHECK(gave_up == 0);
  CHECK(end[0].stats.delivered == (uint32_t)messages);
  CHECK(end[1].stats.delivered == (uint32_t)messages);
}

int main(void) {
  test_send_and_ack();
  test_resend_and_give_up();
  test_receive();
  test_restart();
  test_bad();
  test_too_long();
  simulate(0.0, 100, "no loss");
  simulate(0.2, 100, "20% loss");
  simulate(0.3, 100, "30% loss");
  printf("rdt: %d checks, %d failed\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
