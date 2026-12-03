#pragma once

// Reliable delivery for the game's messages over UDP: sequence numbers,
// ACKs and resends, stop-and-wait.
//
// Every datagram is one line of text, "<seq> <TYPE> <args>":
//
//   7 FIRE B 7          a message; seq counts up from 1, per sender
//   0 ACK 7             "I got your 7"; ACKs carry seq 0 and aren't ACKed
//
// Stop-and-wait: each side has at most one message out at a time. It's
// resent every RDT_RESEND_MS until its ACK arrives; after RDT_MAX_TRIES
// sends without one, the sender gives up (the peer is gone). The receiver
// ACKs everything, including duplicates (the ACK may have been the thing
// that got lost), but hands each message to the game only once.
//
// A HELLO with seq 1 after other messages means the peer restarted: the
// receiving side starts over (so the Python player can be restarted without
// rebooting the VM).
//
// This file is the protocol only: no sockets, no clock, no libc. The caller
// passes the time in and sends what it's told to (rdt_conn.h does that over
// the kernel's sockets; tests/net drives it directly).

#include <stdint.h>

#ifndef RDT_RESEND_MS
#define RDT_RESEND_MS 500 // (overridable only so host tests run faster)
#endif
#define RDT_MAX_TRIES 20
#define RDT_MAX_MSG 200 // the longest datagram, "<seq> <TYPE> <args>"

// rdt_receive's results
#define RDT_NOTHING 0   // nothing for the game (a stale ACK, say)
#define RDT_DELIVER 1   // a new message for the game; send the ACK
#define RDT_DUPLICATE 2 // seen it already: send the ACK again, don't apply it
#define RDT_ACKED 3     // our message got there: rdt_send can go again
#define RDT_BAD (-1)    // not a message

// errors
#define RDT_BUSY (-2)     // the last message hasn't been ACKed yet
#define RDT_TOO_LONG (-3) // doesn't fit in RDT_MAX_MSG
#define RDT_GAVE_UP (-4)  // RDT_MAX_TRIES sends, no ACK

struct rdt_stats {
  uint32_t sent;       // messages sent (not counting resends)
  uint32_t resends;    // extra sends because an ACK didn't come in time
  uint32_t acked;      // messages that got their ACK
  uint32_t delivered;  // messages handed to the game
  uint32_t duplicates; // messages received again (and ACKed again)
  uint32_t bad;        // datagrams that weren't messages
  uint32_t gave_up;    // messages that never got an ACK
};

struct rdt {
  uint32_t next_seq;  // the sequence number our next message gets
  uint32_t delivered; // the peer's last sequence number we delivered
  int waiting;        // out hasn't been ACKed yet
  uint32_t out_seq;   // its sequence number
  int out_len;
  char out[RDT_MAX_MSG]; // our last message, as sent (not 0-terminated)
  uint64_t sent_ms;      // when it was last sent
  int tries;             // how many times it's been sent
  struct rdt_stats stats;
};

void rdt_init(struct rdt *r);

// Starts sending msg ("TYPE args", without the seq). On success, send the
// returned number of bytes of r->out now. Fails with RDT_BUSY while the
// last message is still waiting for its ACK.
int rdt_send(struct rdt *r, const char *msg, uint64_t now_ms);

// Handles one received datagram (data, len). Returns one of the results
// above. For RDT_DELIVER, body gets the message ("TYPE args",
// 0-terminated, at most body_cap bytes with the 0). For RDT_DELIVER and
// RDT_DUPLICATE, ack gets the ACK to send back (*ack_len bytes; 24 is
// always enough).
int rdt_receive(struct rdt *r, const char *data, int len, char *body,
                int body_cap, char *ack, int ack_cap, int *ack_len);

// The timer: call it often (every few ms). Returns the number of bytes of
// r->out to send again if it's time to resend, 0 if there's nothing to do,
// or RDT_GAVE_UP (once) when the last try ran out without an ACK.
int rdt_poll(struct rdt *r, uint64_t now_ms);

// Milliseconds until rdt_poll has something to do (-1: nothing waiting).
int64_t rdt_next_timeout(const struct rdt *r, uint64_t now_ms);
