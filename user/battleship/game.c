#include <netinet/in.h>
#include <sched.h>
#include <sys/socket.h>
#include <unistd.h>

static int fd;
static struct sockaddr_in peer;
static unsigned seq;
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
static void send_message(const char *type, const char *args) {
  char buf[128], *p = number(buf, __atomic_add_fetch(&seq, 1, __ATOMIC_RELAXED));
  *p++ = ' ';
  p = word(p, type);
  if (*args) {
    *p++ = ' ';
    p = word(p, args);
  }
  sendto(fd, buf, p - buf, 0, (struct sockaddr *)&peer, sizeof(peer));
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
void network_thread(void) {
  char buf[128];
  for (;;) {
    ssize_t n = recvfrom(fd, buf, sizeof(buf) - 1, 0, 0, 0);
    if (n <= 0)
      continue;
    buf[n] = 0;
    char *p = buf;
    token(&p);
    char *type = token(&p);
    if (equal(type, "FIRE")) {
      int r = parse_number(&p);
      while (*p == ' ')
        p++;
      int c = parse_number(&p);
      if (r < 0 || r >= 10 || c < 0 || c >= 10)
        continue;
      int hit = own[r][c] == 'S';
      int ship = ships[r][c];
      if (hit) {
        own[r][c] = 'X';
        remaining--;
        ship_remaining[ship]--;
      } else if (own[r][c] == '.')
        own[r][c] = 'o';
      const char *status = !hit ? "MISS" : ship_remaining[ship] ? "HIT" : "SUNK";
      char args[48], *q = number(args, r);
      *q++ = ' ';
      q = number(q, c);
      *q++ = ' ';
      q = word(q, status);
      if (equal(status, "SUNK")) {
        *q++ = ' ';
        q = word(q, ship_name[ship]);
      }
      *q = 0;
      send_message("RESULT", args);
      result_line(r, c, status);
      if (!remaining) {
        output("Winner: peer\n");
        send_message("GAMEOVER", "peer");
      }
    } else if (equal(type, "RESULT")) {
      int r = parse_number(&p);
      while (*p == ' ')
        p++;
      int c = parse_number(&p);
      char *status = token(&p);
      if (r >= 0 && r < 10 && c >= 0 && c < 10) {
        opponent[r][c] = equal(status, "MISS") ? 'o' : 'X';
        result_line(r, c, status);
      }
    } else if (equal(type, "GAMEOVER"))
      output("Winner: you\n");
    else if (equal(type, "QUIT"))
      output("Peer quit\n");
    else if (equal(type, "HELLO"))
      send_message("START", "");
  }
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
  *out = htonl(parts[0] << 24 | parts[1] << 16 | parts[2] << 8 | parts[3]);
  return 0;
}
int main(int argc, char **argv) {
  if (argc < 2 || address(argv[1], &peer.sin_addr.s_addr)) {
    output("usage: battleship peer-ip [loopback-second]\n");
    return 1;
  }
  int port = 4390, remote = 4390;
#ifdef UDP_LOOPBACK
  if (argc > 2) {
    port = 4391;
  } else
    remote = 4391;
#endif
  peer.sin_family = AF_INET;
  peer.sin_port = htons(remote);
  struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = htons(port)};
  fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0 || bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0) {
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
  send_message("HELLO", "");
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
      boards();
    else if (equal(line, "quit")) {
      send_message("QUIT", "");
      return 0;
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
        char msg[32], *q = number(msg, r);
        *q++ = ' ';
        q = number(q, c);
        *q = 0;
        send_message("FIRE", msg);
      } else
        output("Invalid coordinate\n");
    } else
      output("Commands: fire B7, board, quit\n");
  }
  return 0;
}
