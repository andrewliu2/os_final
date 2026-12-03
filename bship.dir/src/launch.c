// /sbin/init for the Battleship disk: picks this VM's role from its MAC
// address and runs /bin/battleship with the right peer.
//
//   ..:01  player 1, 10.0.0.1, waits for the other side's HELLO
//   ..:02  player 2, 10.0.0.2, says HELLO to 10.0.0.1
//   other  QEMU user networking (tools/run_usernet): plays the host at
//          10.0.2.2, where tools/battleship_peer.py --listen 4390 runs
//
// Without a network card (make test) it says so and exits.

#include <unistd.h>

static void say(const char *s) {
  int n = 0;
  while (s[n])
    n++;
  write(1, s, n);
}

static void say_hex(unsigned char b) {
  const char *hex = "0123456789abcdef";
  char text[2] = {hex[b >> 4], hex[b & 15]};
  write(1, text, 2);
}

int main(void) {
  unsigned char mac[6];
  if (getmac(mac) < 0) {
    say("battleship: no network card (start it with tools/run_battleship)\n");
    return 0;
  }

  char *peer;
  say("battleship: mac ");
  for (int i = 0; i < 6; i++) {
    say_hex(mac[i]);
    if (i < 5)
      say(":");
  }
  if (mac[5] == 1) {
    peer = "0.0.0.0";
    say(", player 1 (10.0.0.1), waiting for player 2\n");
  } else if (mac[5] == 2) {
    peer = "10.0.0.1";
    say(", player 2 (10.0.0.2), calling player 1 at 10.0.0.1\n");
  } else {
    peer = "10.0.2.2";
    say(", user networking (10.0.2.15), playing the host at 10.0.2.2\n");
  }

  int drop = net_drop(-1);
  if (drop > 0) {
    char text[4] = {0};
    int n = 0;
    if (drop >= 100)
      text[n++] = '1';
    if (drop >= 10)
      text[n++] = (char)('0' + (drop / 10) % 10);
    text[n++] = (char)('0' + drop % 10);
    say("battleship: the driver drops ");
    say(text);
    say("% of received frames\n");
  }

  char *argv[] = {"/bin/battleship", peer, 0};
  execv(argv[0], argv);
  say("battleship: can't run /bin/battleship\n");
  return 1;
}
