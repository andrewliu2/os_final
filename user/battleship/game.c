#include "rdt_conn.h"
#include <sched.h>
#include <time.h>
#include <unistd.h>

static struct rdt_conn connection;
enum phase {
  SEND_HELLO, WAIT_HELLO, WAIT_START, SEND_START, THEIR_TURN, MY_TURN,
  SEND_FIRE, WAIT_RESULT, SEND_RESULT, SEND_GAMEOVER, SEND_QUIT, FINISHED
};
static enum phase phase;
enum command { NONE, BOARD, QUIT, FIRE };
static int console_command;
static int shot_row, shot_col;
static char reply[64];
static uint64_t finished_at;
static char own[10][10], opponent[10][10];
static int remaining = 17;
static unsigned char ships[10][10];
static int ship_remaining[] = {0, 5, 4, 3, 3, 2};
static const char *ship_name[] = {"", "carrier", "battleship", "cruiser", "submarine", "destroyer"};
static char stack[65536] __attribute__((aligned(16)));
extern long start_thread(struct clone_args *, unsigned long);

static int length(const char *s) {
  int n = 0;
  while (s[n])
    n++;
  return n;
}
static int equal(const char *a, const char *b) {
  while (*a && *a == *b) {
    a++;
    b++;
  }
  return *a == *b;
}
static void output(const char *s) {
  write(1, s, length(s));
}
static char *number(char *p, unsigned n) {
  if (n >= 10)
    p = number(p, n / 10);
  *p++ = '0' + n % 10;
  return p;
}
static char *word(char *p, const char *s) {
  while (*s)
    *p++ = *s++;
  return p;
}
static unsigned parse_number(char **p) {
  unsigned n = 0;
  while (**p >= '0' && **p <= '9')
    n = n * 10 + *(*p)++ - '0';
  return n;
}
static char *token(char **p) {
  while (**p == ' ')
    (*p)++;
  char *s = *p;
  while (**p && **p != ' ')
    (*p)++;
  if (**p)
    *(*p)++ = 0;
  return s;
}
static void boards(void) {
  char line[32];
  output("Own board\n  1234567890\n");
  for (int r = 0; r < 10; r++) {
    line[0] = 'A' + r;
    line[1] = ' ';
    for (int c = 0; c < 10; c++)
      line[2 + c] = own[r][c];
    line[12] = '\n';
    write(1, line, 13);
  }
  output("Opponent board\n  1234567890\n");
  for (int r = 0; r < 10; r++) {
    line[0] = 'A' + r;
    line[1] = ' ';
    for (int c = 0; c < 10; c++)
      line[2 + c] = opponent[r][c];
    line[12] = '\n';
    write(1, line, 13);
  }
}
static void result_line(int r, int c, const char *result) {
  char line[64], *p = word(line, "Shot ");
  *p++ = 'A' + r;
  p = number(p, c + 1);
  *p++ = ' ';
  p = word(p, result);
  *p++ = '\n';
  write(1, line, p - line);
}
static char *coordinates(char *p, int r, int c) {
  p = number(p, r);
  *p++ = ' ';
  return number(p, c);
}
static void my_turn(void) {
  phase = MY_TURN;
  output("Your turn\n");
}
static void finish(void) {
  phase = FINISHED;
  finished_at = rdt_now_ms();
}
static void receive_message(char *msg) {
  char *type = token(&msg);
  if (equal(type, "QUIT")) {
    output("Peer quit\n");
    finish();
  } else if (phase == WAIT_HELLO && equal(type, "HELLO")) {
    phase = SEND_START;
  } else if (phase == WAIT_START && equal(type, "START")) {
    my_turn();
  } else if (phase == THEIR_TURN && equal(type, "GAMEOVER") && equal(msg, "peer")) {
    output("Winner: you\n");
    finish();
  } else if (equal(type, "FIRE") || equal(type, "RESULT")) {
    if (*msg < '0' || *msg > '9')
      return;
    int r = parse_number(&msg);
    if (*msg++ != ' ' || *msg < '0' || *msg > '9')
      return;
    int c = parse_number(&msg);
    if (r < 0 || r >= 10 || c < 0 || c >= 10)
      return;
    if (phase == THEIR_TURN && equal(type, "FIRE")) {
      int ship = ships[r][c];
      char *cell = &own[r][c];
      int sunk = 0;
      if (*cell == 'S') {
        remaining--;
        sunk = --ship_remaining[ship] == 0;
        *cell = 'X';
      } else if (*cell == '.') {
        *cell = 'o';
      }
      const char *status = sunk ? "SUNK" : *cell == 'X' ? "HIT" : "MISS";
      char *p = coordinates(word(reply, "RESULT "), r, c);
      *p++ = ' ';
      p = word(p, status);
      if (sunk) {
        *p++ = ' ';
        p = word(p, ship_name[ship]);
      }
      *p = 0;
      result_line(r, c, status);
      phase = SEND_RESULT;
    } else if (phase == WAIT_RESULT && equal(type, "RESULT") && r == shot_row && c == shot_col) {
      char *status = token(&msg);
      if (!equal(status, "HIT") && !equal(status, "MISS") && !equal(status, "SUNK"))
        return;
      opponent[r][c] = equal(status, "MISS") ? 'o' : 'X';
      result_line(r, c, status);
      phase = THEIR_TURN;
    }
  }
}
static void send_pending(void) {
  if (connection.r.waiting)
    return;
  switch (phase) {
  case SEND_HELLO:
    rdt_conn_send(&connection, "HELLO");
    phase = WAIT_START;
    break;
  case SEND_START:
    rdt_conn_send(&connection, "START");
    phase = THEIR_TURN;
    break;
  case SEND_FIRE: {
    char msg[24];
    *coordinates(word(msg, "FIRE "), shot_row, shot_col) = 0;
    rdt_conn_send(&connection, msg);
    phase = WAIT_RESULT;
    break;
  }
  case SEND_RESULT:
    rdt_conn_send(&connection, reply);
    if (remaining)
      my_turn();
    else {
      output("Winner: peer\n");
      phase = SEND_GAMEOVER;
    }
    break;
  case SEND_GAMEOVER:
    rdt_conn_send(&connection, "GAMEOVER peer");
    finish();
    break;
  case SEND_QUIT:
    rdt_conn_send(&connection, "QUIT");
    finish();
    break;
  default:
    break;
  }
}
void network_thread(void) {
  for (;;) {
    send_pending();
    int command = __atomic_exchange_n(&console_command, NONE, __ATOMIC_ACQ_REL);
    if (command == BOARD) {
      boards();
    } else if (command == QUIT && phase != FINISHED && remaining) {
      if (phase == WAIT_HELLO)
        _exit(0);
      phase = SEND_QUIT;
    } else if (command >= FIRE) {
      int cell = command - FIRE;
      if (phase != MY_TURN)
        output("Wait for your turn\n");
      else if (opponent[cell / 10][cell % 10] != '.')
        output("Already fired there\n");
      else {
        shot_row = cell / 10;
        shot_col = cell % 10;
        phase = SEND_FIRE;
      }
    }
    if (phase == FINISHED && !connection.r.waiting &&
        rdt_now_ms() - finished_at >= 6 * RDT_RESEND_MS)
      _exit(0);
    char msg[RDT_MAX_MSG];
    int received = rdt_conn_poll(&connection, msg, sizeof(msg), 5);
    if (received == RDT_GAVE_UP) {
      output("Peer stopped responding\n");
      _exit(1);
    }
    if (received == 1)
      receive_message(msg);
  }
}
static void submit(int command) {
  while (__atomic_load_n(&console_command, __ATOMIC_ACQUIRE) != NONE)
    sched_yield();
  __atomic_store_n(&console_command, command, __ATOMIC_RELEASE);
}
static int address(const char *s, uint32_t *out) {
  unsigned parts[4];
  for (int i = 0; i < 4; i++) {
    if (*s < '0' || *s > '9')
      return -1;
    unsigned n = 0;
    while (*s >= '0' && *s <= '9')
      n = n * 10 + *s++ - '0';
    if (n > 255)
      return -1;
    parts[i] = n;
    if (i < 3 && *s++ != '.')
      return -1;
  }
  if (*s)
    return -1;
  *out = parts[0] << 24 | parts[1] << 16 | parts[2] << 8 | parts[3];
  return 0;
}
int main(int argc, char **argv) {
  uint32_t peer_ip;
  if (argc < 2 || address(argv[1], &peer_ip)) {
    output("usage: battleship peer-ip (0.0.0.0 to listen)\n");
    return 1;
  }
  int port = 4390, remote = 4390;
#ifdef UDP_LOOPBACK
  if (argc > 2) {
    port = 4391;
    peer_ip = 0;
  } else
    remote = 4391;
#endif
  phase = peer_ip ? SEND_HELLO : WAIT_HELLO;
  if (rdt_conn_open(&connection, port, peer_ip, remote) < 0) {
    output("socket bind failed\n");
    return 1;
  }
  for (int r = 0; r < 10; r++)
    for (int c = 0; c < 10; c++)
      own[r][c] = opponent[r][c] = '.';
  for (int r = 0; r < 5; r++)
    for (int c = 0; c < ship_remaining[r + 1]; c++) {
      own[r][c] = 'S';
      ships[r][c] = r + 1;
    }
  struct clone_args args = {.flags =
                                CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD,
                            .stack = (unsigned long)stack,
                            .stack_size = sizeof(stack)};
  if (start_thread(&args, sizeof(args)) < 0) {
    output("thread failed\n");
    return 1;
  }
  output("game listening\n");
  char line[64];
  int used = 0;
  char ch;
  while (read(0, &ch, 1) == 1) {
    if (ch != '\n') {
      if (used < (int)sizeof(line) - 1)
        line[used++] = ch;
      continue;
    }
    line[used] = 0;
    used = 0;
    if (equal(line, "board"))
      submit(BOARD);
    else if (equal(line, "quit")) {
      break;
    } else if (line[0] == 'f' && line[1] == 'i' && line[2] == 'r' && line[3] == 'e' &&
               line[4] == ' ') {
      char *p = line + 5;
      int r = *p++;
      if (r >= 'a' && r <= 'j')
        r -= 'a';
      else
        r -= 'A';
      int c = parse_number(&p) - 1;
      if (r >= 0 && r < 10 && c >= 0 && c < 10 && !*p) {
        submit(FIRE + r * 10 + c);
      } else
        output("Invalid coordinate\n");
    } else
      output("Commands: fire B7, board, quit\n");
  }
  submit(QUIT);
  for (;;) {
    struct timespec delay = {1, 0};
    nanosleep(&delay, 0);
  }
}
