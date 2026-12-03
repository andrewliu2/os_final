// rdt.h over a UDP socket on our kernel: see rdt_conn.h.

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("no-tree-loop-distribute-patterns")
#endif

#include "rdt_conn.h"

#include <errno.h>
#include <time.h>
#include <unistd.h>

// Linux's numbers and constants (Part 3 implements these)
#define SYS_SOCKET 41
#define SYS_SENDTO 44
#define SYS_RECVFROM 45
#define SYS_BIND 49
#define AF_INET 2
#define SOCK_DGRAM 2
#define MSG_DONTWAIT 0x40

// struct sockaddr_in: port and address big-endian
struct addr {
  uint16_t family;
  uint8_t port[2];
  uint8_t ip[4];
  uint8_t zero[8];
};

static void make_addr(struct addr *a, uint32_t ip, uint16_t port) {
  a->family = AF_INET;
  a->port[0] = (uint8_t)(port >> 8);
  a->port[1] = (uint8_t)port;
  a->ip[0] = (uint8_t)(ip >> 24);
  a->ip[1] = (uint8_t)(ip >> 16);
  a->ip[2] = (uint8_t)(ip >> 8);
  a->ip[3] = (uint8_t)ip;
  for (int i = 0; i < 8; i++) {
    a->zero[i] = 0;
  }
}

uint64_t rdt_now_ms(void) {
  struct timespec t;
  if (clock_gettime(CLOCK_MONOTONIC, &t) < 0) {
    return 0;
  }
  return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static void sleep_ms(long ms) {
  struct timespec t = {ms / 1000, (ms % 1000) * 1000000};
  nanosleep(&t, 0);
}

static void send_bytes(struct rdt_conn *c, const char *data, int len) {
  struct addr to;
  make_addr(&to, c->peer_ip, c->peer_port);
  // a lost datagram is what the resends are for: errors don't matter here
  (void)syscall(SYS_SENDTO, c->fd, data, len, 0, &to, sizeof(to));
}

int rdt_conn_open(struct rdt_conn *c, uint16_t local_port, uint32_t peer_ip,
                  uint16_t peer_port) {
  rdt_init(&c->r);
  c->peer_ip = peer_ip;
  c->peer_port = peer_port;
  c->fd = (int)syscall(SYS_SOCKET, AF_INET, SOCK_DGRAM, 0);
  if (c->fd < 0) {
    return -errno;
  }
  struct addr me;
  make_addr(&me, 0, local_port);
  if (syscall(SYS_BIND, c->fd, &me, sizeof(me)) < 0) {
    const int e = errno;
    close(c->fd);
    c->fd = -1;
    return -e;
  }
  return 0;
}

int rdt_conn_send(struct rdt_conn *c, const char *msg) {
  const int n = rdt_send(&c->r, msg, rdt_now_ms());
  if (n < 0) {
    return n;
  }
  send_bytes(c, c->r.out, n);
  return 0;
}

int rdt_conn_poll(struct rdt_conn *c, char *msg, int cap, int timeout_ms) {
  const uint64_t start = rdt_now_ms();
  while (1) {
    // one datagram, if one's waiting
    char data[RDT_MAX_MSG + 32];
    struct addr from;
    int from_len = sizeof(from);
    const long n = syscall(SYS_RECVFROM, c->fd, data, sizeof(data),
                           MSG_DONTWAIT, &from, &from_len);
    if (n >= 0) {
      const uint32_t ip = ((uint32_t)from.ip[0] << 24) |
                          ((uint32_t)from.ip[1] << 16) |
                          ((uint32_t)from.ip[2] << 8) | from.ip[3];
      const uint16_t port = (uint16_t)((from.port[0] << 8) | from.port[1]);
      if (c->peer_ip == 0 || ip == c->peer_ip) {
        // the peer is whoever's talking to us (from whichever port)
        c->peer_ip = ip;
        c->peer_port = port;

        char ack[24];
        int ack_len = 0;
        const int what = rdt_receive(&c->r, data, (int)n, msg, cap, ack,
                                     sizeof(ack), &ack_len);
        if (ack_len > 0) {
          send_bytes(c, ack, ack_len);
        }
        if (what == RDT_DELIVER) {
          return 1;
        }
      }
    }

    // is a resend due?
    const uint64_t now = rdt_now_ms();
    const int resend = rdt_poll(&c->r, now);
    if (resend == RDT_GAVE_UP) {
      return RDT_GAVE_UP;
    }
    if (resend > 0) {
      send_bytes(c, c->r.out, resend);
    }
    if (now - start >= (uint64_t)timeout_ms) {
      return 0;
    }
    if (n < 0) {
      sleep_ms(5); // (not after a datagram: more may be waiting)
    }
  }
}

void rdt_conn_close(struct rdt_conn *c) {
  if (c->fd >= 0) {
    close(c->fd);
    c->fd = -1;
  }
}
