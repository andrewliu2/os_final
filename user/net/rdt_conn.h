#pragma once

// rdt.h over a UDP socket, for programs running on our kernel: the game's
// network thread loops on rdt_conn_poll, and calls rdt_conn_send when the
// game has something to say.
//
//   struct rdt_conn c;
//   rdt_conn_open(&c, 4390, peer_ip, 4390);
//   rdt_conn_send(&c, "HELLO");
//   while (...) {
//     char msg[RDT_MAX_MSG];
//     int r = rdt_conn_poll(&c, msg, sizeof(msg), 50);
//     if (r == 1) { ...msg is "START", "FIRE 1 6", ... }
//     if (r == RDT_GAVE_UP) { ...the peer is gone... }
//     if (!c.r.waiting && <something to send>) rdt_conn_send(&c, ...);
//   }
//
// It uses socket/bind/sendto/recvfrom (Part 3) through syscall(), by their
// Linux numbers, and clock_gettime and nanosleep for the resend timer.

#include "rdt.h"

struct rdt_conn {
  int fd;
  uint32_t peer_ip;   // host order: 10.0.0.2 is 0x0A000002; 0 = anyone
  uint16_t peer_port; // where our messages go (follows the peer's replies)
  struct rdt r;
};

// Opens a UDP socket on local_port. With peer_ip 0, the first datagram's
// sender becomes the peer (for a side that waits for a HELLO). Returns 0,
// or -errno.
int rdt_conn_open(struct rdt_conn *c, uint16_t local_port, uint32_t peer_ip,
                  uint16_t peer_port);

// Starts sending msg ("TYPE args"). RDT_BUSY while the last one is still
// waiting for its ACK; 0 once it's sent.
int rdt_conn_send(struct rdt_conn *c, const char *msg);

// Receives, ACKs and resends for up to timeout_ms (0: just what's waiting).
// Returns 1 with the next new message in msg, 0 if none came in time, or
// RDT_GAVE_UP if the peer stopped answering our last message.
int rdt_conn_poll(struct rdt_conn *c, char *msg, int cap, int timeout_ms);

// Milliseconds since boot (clock_gettime).
uint64_t rdt_now_ms(void);

void rdt_conn_close(struct rdt_conn *c);
