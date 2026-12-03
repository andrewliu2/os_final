// A deliberately simple player 1, built on user/net/rdt.c over a host UDP
// socket, to check rdt.c and tools/battleship_peer.py agree on the wire:
//
//   rdt_host_peer <port> [drop] [seed]
//
// It sends HELLO to 127.0.0.1:<port>, then fires at A1, A2, ... J10 in
// order ("FIRE 0 0", "FIRE 0 1", ..., the game's 0-9 coordinates) and
// answers every shot with MISS (so it always wins). It drops a
// fraction of what it receives, like the driver's switch. Exit 0 if it won.

#define _POSIX_C_SOURCE 200809L

#include "rdt.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static int fd;
static struct sockaddr_in peer;

static void transmit(const char *data, int len) {
  sendto(fd, data, (size_t)len, 0, (struct sockaddr *)&peer, sizeof(peer));
}

// messages waiting for the one before them to be ACKed
static char outbox[8][RDT_MAX_MSG];
static int out_head = 0, out_count = 0;

static void queue(const char *msg) {
  if (out_count == 8) {
    fprintf(stderr, "outbox full\n");
    exit(2);
  }
  snprintf(outbox[(out_head + out_count) % 8], RDT_MAX_MSG, "%s", msg);
  out_count++;
}

enum { WAIT_START, MY_TURN, WAIT_RESULT, THEIR_TURN, OVER };

int main(int argc, char **argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: %s <port> [drop] [seed]\n", argv[0]);
    return 2;
  }
  const double drop = argc > 2 ? atof(argv[2]) : 0.0;
  srand(argc > 3 ? (unsigned)atoi(argv[3]) : 1u);

  fd = socket(AF_INET, SOCK_DGRAM, 0);
  memset(&peer, 0, sizeof(peer));
  peer.sin_family = AF_INET;
  peer.sin_port = htons((uint16_t)atoi(argv[1]));
  peer.sin_addr.s_addr = htonl(0x7F000001); // 127.0.0.1

  struct rdt r;
  rdt_init(&r);
  int state = WAIT_START;
  int next_shot = 0, pending = -1, won = 0, results = 0;
  uint64_t over_at = 0;
  const uint64_t start = now_ms();
  queue("HELLO");

  while (1) {
    const uint64_t now = now_ms();
    if (now - start > 600000) {
      fprintf(stderr, "timed out\n");
      return 1;
    }
    if (state == OVER && out_count == 0 && !r.waiting &&
        now - over_at > 6 * RDT_RESEND_MS) {
      break;
    }
    if (state == MY_TURN && next_shot < 100) {
      char msg[32];
      pending = next_shot++;
      snprintf(msg, sizeof(msg), "FIRE %d %d", pending / 10, pending % 10);
      queue(msg);
      state = WAIT_RESULT;
    }
    if (!r.waiting && out_count > 0) {
      const int n = rdt_send(&r, outbox[out_head], now);
      if (n < 0) {
        fprintf(stderr, "rdt_send: %d\n", n);
        return 2;
      }
      out_head = (out_head + 1) % 8;
      out_count--;
      transmit(r.out, n);
    }

    struct pollfd p = {fd, POLLIN, 0};
    if (poll(&p, 1, 2) > 0) {
      char data[512];
      const ssize_t n = recv(fd, data, sizeof(data), 0);
      if (n > 0 && (double)rand() / RAND_MAX >= drop) {
        char body[RDT_MAX_MSG], ack[24];
        int ack_len;
        const int what = rdt_receive(&r, data, (int)n, body, sizeof(body),
                                     ack, sizeof(ack), &ack_len);
        if (ack_len > 0) {
          transmit(ack, ack_len);
        }
        if (what == RDT_DELIVER) {
          int row, col;
          if (strcmp(body, "START") == 0 && state == WAIT_START) {
            state = MY_TURN;
          } else if (sscanf(body, "RESULT %d %d", &row, &col) == 2 &&
                     state == WAIT_RESULT) {
            if (row != pending / 10 || col != pending % 10) {
              fprintf(stderr, "RESULT for the wrong cell: %s\n", body);
              return 1;
            }
            results++;
            state = THEIR_TURN;
          } else if (sscanf(body, "FIRE %d %d", &row, &col) == 2) {
            char msg[48];
            snprintf(msg, sizeof(msg), "RESULT %d %d MISS", row, col);
            queue(msg);
            if (state == THEIR_TURN) {
              state = MY_TURN;
            }
          } else if (strncmp(body, "GAMEOVER", 8) == 0) {
            won = strcmp(body, "GAMEOVER peer") == 0; // the loser sends it
            state = OVER;
            over_at = now_ms();
          } else if (strcmp(body, "QUIT") == 0) {
            state = OVER;
            over_at = now_ms();
          } else {
            fprintf(stderr, "unexpected: %s\n", body);
          }
        }
      }
    }

    const int resend = rdt_poll(&r, now_ms());
    if (resend > 0) {
      transmit(r.out, resend);
    } else if (resend == RDT_GAVE_UP) {
      fprintf(stderr, "gave up: no ACK after %d tries\n", RDT_MAX_TRIES);
      if (state != OVER) {
        return 1;
      }
    }
  }

  printf("C peer: %s after %d shots (%d results); sent %u, resends %u, "
         "duplicates %u, bad %u\n",
         won ? "won" : "lost", next_shot, results, r.stats.sent,
         r.stats.resends, r.stats.duplicates, r.stats.bad);
  return won ? 0 : 1;
}
