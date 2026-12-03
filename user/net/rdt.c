// Reliable delivery for the game's messages: see rdt.h.

// GCC turns byte loops into memcpy/memset calls, even freestanding, and
// this libc has neither.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("no-tree-loop-distribute-patterns")
#endif

#include "rdt.h"

// Writes n in decimal at out; returns how many characters.
static int put_number(char *out, int cap, uint32_t n) {
  char digits[10];
  int count = 0;
  do {
    digits[count++] = (char)('0' + n % 10);
    n /= 10;
  } while (n != 0);
  if (count > cap) {
    return -1;
  }
  for (int i = 0; i < count; i++) {
    out[i] = digits[count - 1 - i];
  }
  return count;
}

// Reads a decimal number at data[*at]; false if there isn't one or it
// doesn't fit in 32 bits.
static int get_number(const char *data, int len, int *at, uint32_t *value) {
  uint64_t v = 0;
  int start = *at;
  while (*at < len && data[*at] >= '0' && data[*at] <= '9') {
    v = v * 10 + (uint64_t)(data[*at] - '0');
    if (v > 0xFFFFFFFFu) {
      return 0;
    }
    (*at)++;
  }
  if (*at == start) {
    return 0;
  }
  *value = (uint32_t)v;
  return 1;
}

static int is_word(const char *data, int at, int len, const char *word) {
  int i = 0;
  while (word[i] != 0) {
    if (at + i >= len || data[at + i] != word[i]) {
      return 0;
    }
    i++;
  }
  // the whole token: followed by a space or the end
  return at + i == len || data[at + i] == ' ';
}

static int make_ack(uint32_t seq, char *ack, int cap) {
  // "0 ACK <seq>"
  if (cap < 6) {
    return -1;
  }
  ack[0] = '0';
  ack[1] = ' ';
  ack[2] = 'A';
  ack[3] = 'C';
  ack[4] = 'K';
  ack[5] = ' ';
  const int n = put_number(ack + 6, cap - 6, seq);
  return n < 0 ? -1 : 6 + n;
}

void rdt_init(struct rdt *r) {
  r->next_seq = 1;
  r->delivered = 0;
  r->waiting = 0;
  r->out_seq = 0;
  r->out_len = 0;
  r->sent_ms = 0;
  r->tries = 0;
  r->stats.sent = 0;
  r->stats.resends = 0;
  r->stats.acked = 0;
  r->stats.delivered = 0;
  r->stats.duplicates = 0;
  r->stats.bad = 0;
  r->stats.gave_up = 0;
}

int rdt_send(struct rdt *r, const char *msg, uint64_t now_ms) {
  if (r->waiting) {
    return RDT_BUSY;
  }
  int n = put_number(r->out, RDT_MAX_MSG, r->next_seq);
  if (n < 0 || n + 1 >= RDT_MAX_MSG) {
    return RDT_TOO_LONG;
  }
  r->out[n++] = ' ';
  for (int i = 0; msg[i] != 0; i++) {
    if (n >= RDT_MAX_MSG) {
      return RDT_TOO_LONG;
    }
    r->out[n++] = msg[i];
  }
  r->out_len = n;
  r->out_seq = r->next_seq++;
  r->waiting = 1;
  r->tries = 1;
  r->sent_ms = now_ms;
  r->stats.sent++;
  return n;
}

int rdt_receive(struct rdt *r, const char *data, int len, char *body,
                int body_cap, char *ack, int ack_cap, int *ack_len) {
  *ack_len = 0;
  // the end of the line: trailing newline, CR and NULs don't count
  while (len > 0 && (data[len - 1] == '\n' || data[len - 1] == '\r' ||
                     data[len - 1] == 0)) {
    len--;
  }

  int at = 0;
  uint32_t seq;
  if (!get_number(data, len, &at, &seq) || at >= len || data[at] != ' ') {
    r->stats.bad++;
    return RDT_BAD;
  }
  while (at < len && data[at] == ' ') {
    at++;
  }
  if (at >= len) {
    r->stats.bad++;
    return RDT_BAD;
  }

  if (is_word(data, at, len, "ACK")) {
    at += 3;
    while (at < len && data[at] == ' ') {
      at++;
    }
    uint32_t acked;
    if (!get_number(data, len, &at, &acked) || at != len) {
      r->stats.bad++;
      return RDT_BAD;
    }
    if (r->waiting && acked == r->out_seq) {
      r->waiting = 0;
      r->stats.acked++;
      return RDT_ACKED;
    }
    return RDT_NOTHING; // an ACK we already had, or for something older
  }

  if (seq == 0) {
    r->stats.bad++; // only ACKs have seq 0
    return RDT_BAD;
  }

  // The peer restarted: its HELLO starts over at 1.
  if (seq == 1 && r->delivered > 1 && is_word(data, at, len, "HELLO")) {
    r->delivered = 0;
  }

  const int n = make_ack(seq, ack, ack_cap);
  if (n < 0) {
    return RDT_BAD;
  }
  *ack_len = n;

  if (seq <= r->delivered) {
    r->stats.duplicates++;
    return RDT_DUPLICATE;
  }

  // New. (With stop-and-wait it's always delivered + 1, unless the peer
  // restarted without a HELLO: take it either way.)
  if (body_cap < 1) {
    *ack_len = 0;
    return RDT_BAD;
  }
  int b = 0;
  while (at < len && b < body_cap - 1) {
    body[b++] = data[at++];
  }
  body[b] = 0;
  r->delivered = seq;
  r->stats.delivered++;
  return RDT_DELIVER;
}

int rdt_poll(struct rdt *r, uint64_t now_ms) {
  if (!r->waiting || now_ms - r->sent_ms < RDT_RESEND_MS) {
    return 0;
  }
  if (r->tries >= RDT_MAX_TRIES) {
    r->waiting = 0;
    r->stats.gave_up++;
    return RDT_GAVE_UP;
  }
  r->tries++;
  r->sent_ms = now_ms;
  r->stats.resends++;
  return r->out_len;
}

int64_t rdt_next_timeout(const struct rdt *r, uint64_t now_ms) {
  if (!r->waiting) {
    return -1;
  }
  const uint64_t due = r->sent_ms + RDT_RESEND_MS;
  return due <= now_ms ? 0 : (int64_t)(due - now_ms);
}
