#!/usr/bin/env python3
"""A Battleship player on the host, to test the kernel's game against.

It speaks the game's protocol over UDP with the same reliability rules as
user/net/rdt.c: "<seq> <TYPE> <args>" per datagram, "0 ACK <seq>" back,
stop-and-wait, a resend every 500 ms, giving up after 20 tries.

With QEMU user networking (-netdev user), the guest is 10.0.2.15 and reaches
the host as 10.0.2.2. Two ways to play:

  The guest starts (sends HELLO to 10.0.2.2:4390); this waits for it:
      tools/battleship_peer.py --listen 4390

  This starts; QEMU forwards a host port to the guest's 4390
  (-netdev user,id=n0,hostfwd=udp:127.0.0.1:14390-10.0.2.15:4390):
      tools/battleship_peer.py --connect 127.0.0.1:14390

Messages (the format of user/battleship/game.c):

  HELLO                          let's play (the game sends it on start)
  START                          the answer to HELLO
  FIRE <row> <col>               0-9 each: FIRE 1 6 is the console's fire B7
  RESULT <row> <col> HIT|MISS|SUNK [ship]
  GAMEOVER peer                  sent by the player who lost: "you won"
  QUIT

--coords letter1 switches coordinates to FIRE B 7 (rows A-J, columns 1-10).
With --connect we send HELLO and fire first; with --listen we wait for a
HELLO, answer START, and let the other side fire first.
--drop 0.2 drops 20% of the datagrams it receives, like the driver's switch.
--interactive lets you aim (fire B7, board, quit) instead of the computer.
--self-test runs its own tests and exits.

At the end it prints a STATS line (JSON) with the resend counts.
"""

import argparse
import collections
import json
import os
import random
import re
import select
import socket
import sys
import time

RESEND_S = 0.5
MAX_TRIES = 20
MAX_MSG = 200
LINGER_S = 6 * RESEND_S  # after the game: 6 resends' worth of re-ACKing
SIZE = 10
ROWS = "ABCDEFGHIJ"
SHIPS = [("carrier", 5), ("battleship", 4), ("cruiser", 3),
         ("submarine", 3), ("destroyer", 2)]


class PeerGone(Exception):
    """RDT gave up: MAX_TRIES sends without an ACK."""


####################################################################
# Reliable delivery (the same rules as user/net/rdt.c)
####################################################################

class Reliable:
    """Sequence numbers, ACKs and resends; stop-and-wait with an outbox.

    transmit(bytes) puts a datagram on the wire; clock() is seconds.
    """

    MESSAGE = re.compile(rb"^(\d+) +(\S.*)$", re.S)
    ACK = re.compile(rb"^ACK +(\d+)$")

    def __init__(self, transmit, clock=time.monotonic, log=None):
        self.transmit = transmit
        self.clock = clock
        self.log = log or (lambda *_: None)
        self.next_seq = 1
        self.delivered = 0  # the peer's last seq handed to the game
        self.waiting = None  # (seq, datagram) not ACKed yet
        self.sent_at = 0.0
        self.tries = 0
        self.outbox = collections.deque()
        self.stats = collections.Counter()

    def send(self, msg):
        """Queues msg ("TYPE args"); it goes once the last one is ACKed."""
        data = f"{self.next_seq + len(self.outbox)} {msg}".encode()
        if len(data) > MAX_MSG:
            raise ValueError(f"message too long: {msg!r}")
        self.outbox.append(msg)
        self._pump()

    def idle(self):
        return self.waiting is None and not self.outbox

    def _pump(self):
        if self.waiting is not None or not self.outbox:
            return
        msg = self.outbox.popleft()
        seq = self.next_seq
        self.next_seq += 1
        data = f"{seq} {msg}".encode()
        self.waiting = (seq, data)
        self.tries = 1
        self.sent_at = self.clock()
        self.stats["sent"] += 1
        self.log("send", data)
        self.transmit(data)

    def receive(self, data):
        """Handles one datagram; returns the new message (str) or None."""
        data = data.rstrip(b"\r\n\0")
        m = self.MESSAGE.match(data)
        if m is None or int(m.group(1)) > 0xFFFFFFFF:
            self.stats["bad"] += 1
            self.log("bad", data)
            return None
        seq, rest = int(m.group(1)), m.group(2)

        ack = self.ACK.match(rest)
        if ack is not None:
            acked = int(ack.group(1))
            if self.waiting is not None and acked == self.waiting[0]:
                self.log("acked", data)
                self.waiting = None
                self.stats["acked"] += 1
                self._pump()
            return None
        if rest.startswith(b"ACK"):
            if rest == b"ACK" or rest[3:4] == b" ":
                self.stats["bad"] += 1  # "ACK" without a number
                return None
        if seq == 0:
            self.stats["bad"] += 1
            return None

        # a restarted peer starts over with "1 HELLO"
        if seq == 1 and self.delivered > 1 and (
                rest == b"HELLO" or rest.startswith(b"HELLO ")):
            self.delivered = 0

        self.transmit(f"0 ACK {seq}".encode())
        if seq <= self.delivered:
            self.stats["duplicates"] += 1
            self.log("dup", data)
            return None
        self.delivered = seq
        self.stats["delivered"] += 1
        self.log("recv", data)
        return rest.decode(errors="replace")

    def poll(self):
        """Resends if it's time; raises PeerGone after MAX_TRIES."""
        if self.waiting is None:
            return
        if self.clock() - self.sent_at < RESEND_S:
            return
        if self.tries >= MAX_TRIES:
            self.stats["gave_up"] += 1
            self.waiting = None
            raise PeerGone()
        self.tries += 1
        self.sent_at = self.clock()
        self.stats["resends"] += 1
        self.log("resend", self.waiting[1])
        self.transmit(self.waiting[1])


####################################################################
# The game
####################################################################

class Board:
    """Our ships, and the opponent's shots at them."""

    def __init__(self, rng):
        self.ship_at = {}  # (r, c) -> name
        self.cells = {}  # name -> set of (r, c)
        self.hits = set()
        self.misses = set()
        for name, length in SHIPS:
            while True:
                across = rng.random() < 0.5
                r = rng.randrange(SIZE if across else SIZE - length + 1)
                c = rng.randrange(SIZE - length + 1 if across else SIZE)
                cells = [(r, c + i) if across else (r + i, c)
                         for i in range(length)]
                if not any(cell in self.ship_at for cell in cells):
                    break
            self.cells[name] = set(cells)
            for cell in cells:
                self.ship_at[cell] = name

    def shoot(self, r, c):
        """Returns ("HIT" | "MISS" | "SUNK", ship name or None)."""
        name = self.ship_at.get((r, c))
        if name is None:
            self.misses.add((r, c))
            return "MISS", None
        if (r, c) in self.hits:
            return "HIT", None  # again: no new damage
        self.hits.add((r, c))
        if self.cells[name] <= self.hits:
            return "SUNK", name
        return "HIT", None

    def all_sunk(self):
        return set(self.ship_at) <= self.hits


class Tracker:
    """What we know about the opponent's board, and where to shoot next."""

    def __init__(self, rng):
        self.rng = rng
        self.known = {}  # (r, c) -> "X" hit, "o" miss
        self.hunting = []  # hits whose ship isn't known to be sunk

    def record(self, r, c, outcome):
        self.known[(r, c)] = "o" if outcome == "MISS" else "X"
        if outcome == "HIT":
            self.hunting.append((r, c))
        elif outcome == "SUNK":
            self.hunting = [h for h in self.hunting if h != (r, c)]
            # (the rest of that ship's hits may stay: they just get probed)

    def choose(self):
        """Next cell: next to an unfinished hit, else a checkerboard cell."""
        for hr, hc in reversed(self.hunting):
            around = [(hr + dr, hc + dc)
                      for dr, dc in ((1, 0), (-1, 0), (0, 1), (0, -1))]
            around = [(r, c) for r, c in around
                      if 0 <= r < SIZE and 0 <= c < SIZE
                      and (r, c) not in self.known]
            if around:
                return self.rng.choice(around)
            self.hunting.remove((hr, hc))
        unknown = [(r, c) for r in range(SIZE) for c in range(SIZE)
                   if (r, c) not in self.known]
        parity = [cell for cell in unknown if sum(cell) % 2 == 0]
        return self.rng.choice(parity or unknown)


def render(board, tracker):
    lines = ["   their board            our board"]
    lines.append("   " + " ".join(str(i + 1)[-1] for i in range(SIZE)) +
                 "    " + " ".join(str(i + 1)[-1] for i in range(SIZE)))
    for r in range(SIZE):
        theirs = " ".join(tracker.known.get((r, c), ".") for c in range(SIZE))
        ours = []
        for c in range(SIZE):
            if (r, c) in board.hits:
                ours.append("X")
            elif (r, c) in board.misses:
                ours.append("o")
            elif (r, c) in board.ship_at:
                ours.append(board.ship_at[(r, c)][0].upper())
            else:
                ours.append(".")
        lines.append(f" {ROWS[r]} {theirs}  {ROWS[r]} {' '.join(ours)}")
    return "\n".join(lines)


class Coords:
    """Wire coordinates: "1 6" (zero, the default) or "B 7" (letter1)."""

    def __init__(self, style):
        self.style = style

    def format(self, r, c):
        if self.style == "zero":
            return f"{r} {c}"
        return f"{ROWS[r]} {c + 1}"

    def parse(self, row, col):
        """(r, c) from the two tokens, or None."""
        try:
            if self.style == "zero":
                r, c = int(row), int(col)
            else:
                r, c = ROWS.index(row.upper()), int(col) - 1
                if len(row) != 1:
                    return None
        except ValueError:
            return None
        if 0 <= r < SIZE and 0 <= c < SIZE:
            return r, c
        return None


def parse_command(line):
    """"fire B7" / "fire b 7" -> (r, c); other commands -> the word."""
    words = line.strip().lower().split()
    if not words:
        return None
    if words[0] == "fire":
        m = re.fullmatch(r"([a-j])\s*(10|[1-9])", "".join(words[1:]))
        if m:
            return ROWS.index(m.group(1).upper()), int(m.group(2)) - 1
        return "bad"
    return words[0]


class Player:
    """One side of a game. Feed it datagrams and ticks; it sends through
    transmit. No sockets or real time in here, so tests can drive it."""

    def __init__(self, transmit, first, rng, clock=time.monotonic,
                 coords="zero", out=print, verbose=False, chooser=None):
        self.first = first  # player 1: sends HELLO, fires first
        self.me = 1 if first else 2
        self.rng = rng
        self.clock = clock
        self.out = out
        self.verbose = verbose
        self.coords = Coords(coords)
        self.chooser = chooser  # None: the computer aims
        self.rdt = Reliable(transmit, clock,
                            log=self._log if verbose else None)
        self.state = "idle"
        self.result = None  # "won", "lost", "quit", "peer gone"
        self.shots = 0
        self.started = None
        self.over_at = None
        self.pending_shot = None
        self._new_game()

    def _log(self, what, data):
        self.out(f"  [{what:6}] {data.decode(errors='replace')}")

    def _new_game(self):
        self.board = Board(self.rng)
        self.tracker = Tracker(self.rng)
        self.shots = 0
        self.pending_shot = None

    def start(self):
        if self.first:
            self.state = "wait_start"
            self.rdt.send("HELLO")
        else:
            self.state = "wait_hello"

    def finished(self):
        """Over, our last message ACKed, and a while to re-ACK theirs (if
        our ACK of their GAMEOVER was lost, they're still resending it)."""
        return (self.over_at is not None and self.rdt.idle()
                and self.clock() - self.over_at > LINGER_S)

    def _end(self, result):
        if self.result is None:
            self.result = result
            self.state = "over"
            self.over_at = self.clock()

    def my_turn(self):
        return self.state == "my_turn"

    def fire(self, r, c):
        self.pending_shot = (r, c)
        self.shots += 1
        self.state = "wait_result"
        self.rdt.send(f"FIRE {self.coords.format(r, c)}")

    def quit(self):
        self.rdt.send("QUIT")
        self._end("quit")

    def tick(self):
        """Timers, and the computer's turn. Raises PeerGone."""
        try:
            self.rdt.poll()
        except PeerGone:
            if self.result is None:
                self.result = "peer gone"
            self.state = "over"
            self.over_at = self.over_at or self.clock()
            raise
        if self.state == "my_turn" and self.chooser is None:
            self.fire(*self.tracker.choose())

    def on_datagram(self, data):
        msg = self.rdt.receive(data)
        if msg is not None:
            self._handle(msg.split())

    def _handle(self, words):
        kind, args = words[0], words[1:]
        if kind == "HELLO":
            if self.first:
                return  # two player 1s: ignore
            if self.state != "wait_hello":
                self.out("peer restarted: new game")
                self._new_game()
                self.result = None
                self.over_at = None
            self.started = self.clock()
            self.state = "their_turn"
            self.rdt.send("START")
            self.out("HELLO from player 1: we're player 2, they fire first")
        elif kind == "START" and self.state == "wait_start":
            self.started = self.clock()
            self.state = "my_turn"
            self.out("START: we're player 1, we fire first")
        elif kind == "FIRE" and len(args) == 2 and \
                self.state in ("their_turn", "wait_result", "my_turn"):
            cell = self.coords.parse(*args)
            if cell is None:
                self.out(f"bad FIRE {' '.join(args)}: ignored")
                return
            outcome, ship = self.board.shoot(*cell)
            where = self.coords.format(*cell)
            self.rdt.send(f"RESULT {where} {outcome}" +
                          (f" {ship}" if ship else ""))
            self.out(f"they fire {where}: {outcome}" +
                     (f" ({ship})" if ship else ""))
            if self.board.all_sunk():
                self.rdt.send("GAMEOVER peer")
                self.out("all our ships are sunk: we lost")
                self._end("lost")
            elif self.state == "their_turn":
                self.state = "my_turn"
        elif kind == "RESULT" and len(args) >= 3 and \
                self.state == "wait_result":
            cell = self.coords.parse(args[0], args[1])
            outcome = args[2]
            if cell != self.pending_shot or \
                    outcome not in ("HIT", "MISS", "SUNK"):
                self.out(f"unexpected RESULT {' '.join(args)}: ignored")
                return
            self.tracker.record(*cell, outcome)
            self.out(f"we fire {self.coords.format(*cell)}: {outcome}" +
                     (f" ({args[3]})" if len(args) > 3 else ""))
            if self.verbose:
                self.out(render(self.board, self.tracker))
            self.state = "their_turn"
        elif kind == "GAMEOVER":
            # The loser sends it: "peer" (or nothing, or our player number)
            # means we won. Anything else names the other side.
            winner = args[0] if args else "peer"
            won = winner in ("peer", "you", str(self.me))
            self.out(f"GAMEOVER {winner}: we {'won' if won else 'lost'}")
            self._end("won" if won else "lost")
        elif kind == "QUIT":
            self.out("they quit")
            self._end("quit")
        else:
            self.out(f"unexpected {' '.join(words)} "
                     f"(while {self.state}): ignored")

    def stats(self):
        s = dict(self.rdt.stats)
        s.update(result=self.result, shots=self.shots, player=self.me)
        if self.started is not None:
            s["seconds"] = round(self.clock() - self.started, 2)
        return s


####################################################################
# The network loop
####################################################################

def run(args):
    rng = random.Random(args.seed)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    peer = None
    if args.connect:
        host, _, port = args.connect.rpartition(":")
        peer = (socket.gethostbyname(host or "127.0.0.1"), int(port))
        sock.bind(("0.0.0.0", args.port))
    else:
        sock.bind(("0.0.0.0", args.listen))
    drop_rng = random.Random(None if args.seed is None else args.seed + 1)

    def transmit(data):
        if peer is not None:
            sock.sendto(data, peer)

    interactive = args.interactive
    player = Player(transmit, first=bool(args.connect), rng=rng,
                    coords=args.coords, verbose=args.verbose,
                    chooser="human" if interactive else None)
    where = f"{peer[0]}:{peer[1]}" if peer else \
        f"port {sock.getsockname()[1]}"
    print(f"player {player.me}, {'talking to' if peer else 'waiting on'} "
          f"{where}" + (f", dropping {args.drop:.0%} of what arrives"
                        if args.drop else ""))
    if args.verbose or interactive:
        print(render(player.board, player.tracker))
    player.start()

    prompted = False
    deadline = time.monotonic() + args.timeout if args.timeout else None
    exit_code = 0
    try:
        while not player.finished():
            if deadline and time.monotonic() > deadline:
                print("timed out")
                exit_code = 1
                break
            if interactive and player.my_turn() and not prompted:
                print("your turn (fire B7, board, quit)> ", end="", flush=True)
                prompted = True
            watch = [sock] + ([sys.stdin] if interactive else [])
            ready, _, _ = select.select(watch, [], [], 0.01)
            if sock in ready:
                data, sender = sock.recvfrom(2048)
                if peer is None or sender[0] == peer[0]:
                    peer = sender  # (replies go where it came from)
                    if args.drop and drop_rng.random() < args.drop:
                        if args.verbose:
                            print(f"  [drop  ] {data.decode(errors='replace')}")
                    else:
                        player.on_datagram(data)
            if interactive and sys.stdin in ready:
                line = sys.stdin.readline()
                prompted = False
                cmd = parse_command(line) if line else "quit"
                if cmd == "board" or cmd is None:
                    print(render(player.board, player.tracker))
                elif cmd == "quit":
                    player.quit()
                elif isinstance(cmd, tuple) and player.my_turn():
                    if cmd in player.tracker.known:
                        print("already fired there")
                    else:
                        player.fire(*cmd)
                elif isinstance(cmd, tuple):
                    print("not your turn")
                else:
                    print("commands: fire B7, board, quit")
            player.tick()
    except PeerGone:
        print(f"no ACK after {MAX_TRIES} tries: the peer is gone")
        # (after GAMEOVER the game was already decided: not a failure)
        exit_code = 0 if player.result in ("won", "lost") else 1
    except KeyboardInterrupt:
        player.quit()
        exit_code = 1
    if player.result in ("won", "lost"):
        print(f"we {player.result} in {player.shots} shots")
    print("STATS " + json.dumps(player.stats(), sort_keys=True))
    return exit_code


####################################################################
# Self-test
####################################################################

class FakeClock:
    def __init__(self):
        self.now = 0.0

    def __call__(self):
        return self.now


def self_test():
    failures = []

    def check(cond, what):
        if not cond:
            failures.append(what)
            print("  FAIL", what)

    # Reliable: the same cases as tests/net/test_rdt.c
    clock = FakeClock()
    wire = []
    r = Reliable(wire.append, clock)
    r.send("HELLO")
    r.send("FIRE A 1")  # waits in the outbox
    check(wire == [b"1 HELLO"], "first send")
    check(r.receive(b"0 ACK 2") is None and r.waiting, "wrong ACK ignored")
    r.receive(b"0 ACK 1")
    check(wire[-1] == b"2 FIRE A 1", "outbox goes after the ACK")
    for _ in range(MAX_TRIES - 1):
        clock.now += 0.499
        r.poll()
        clock.now += 0.001
        r.poll()
    check(wire.count(b"2 FIRE A 1") == MAX_TRIES, "20 sends in all")
    clock.now += 0.5
    try:
        r.poll()
        check(False, "gives up")
    except PeerGone:
        pass

    wire.clear()
    r = Reliable(wire.append, clock)
    check(r.receive(b"1 START") == "START", "deliver")
    check(wire == [b"0 ACK 1"], "ACK it")
    check(r.receive(b"1 START\r\n") is None, "duplicate not delivered")
    check(wire == [b"0 ACK 1", b"0 ACK 1"], "duplicate ACKed again")
    check(r.receive(b"2 RESULT B 7 SUNK destroyer\n") ==
          "RESULT B 7 SUNK destroyer", "strip newline")
    check(r.receive(b"1 HELLO") == "HELLO", "a restart's HELLO")
    for bad in [b"", b"HELLO", b"5", b"5 ", b"0 HELLO", b"0 ACK",
                b"0 ACK x", b"x1 HELLO", b"99999999999 HELLO"]:
        n = len(wire)
        check(r.receive(bad) is None and len(wire) == n, f"bad {bad!r}")

    # coordinates and commands
    c = Coords("letter1")
    check(c.format(1, 6) == "B 7" and c.parse("B", "7") == (1, 6), "B 7")
    check(c.parse("K", "1") is None and c.parse("A", "11") is None, "range")
    z = Coords("zero")
    check(z.format(1, 6) == "1 6" and z.parse("1", "6") == (1, 6), "1 6")
    check(parse_command("fire B7") == (1, 6), "fire B7")
    check(parse_command("FIRE j 10") == (9, 9), "fire j 10")
    check(parse_command("fire Z9") == "bad", "fire Z9")

    # a board: ships don't overlap, sinking works
    rng = random.Random(1)
    b = Board(rng)
    check(len(b.ship_at) == sum(n for _, n in SHIPS), "no overlap")
    outcomes = [b.shoot(r, c)[0] for r in range(SIZE) for c in range(SIZE)]
    check(outcomes.count("SUNK") == len(SHIPS), "each ship sinks once")
    check(b.all_sunk(), "all sunk")

    # whole games between two Players over a simulated lossy link
    for loss in (0.0, 0.2):
        for seed in range(3):
            result = simulate_game(loss, seed)
            check(result is not None, f"game at {loss:.0%} loss, seed {seed}")

    if failures:
        print(f"self-test: {len(failures)} failed")
        return 1
    print("self-test: ok")
    return 0


def simulate_game(loss, seed):
    """Two Players, simulated time; returns their stats or None."""
    clock = FakeClock()
    rng = random.Random(seed)
    queue = []  # (arrival time, to, data)

    def link(to):
        def transmit(data):
            if rng.random() >= loss:
                queue.append((clock.now + 0.001, to, data))
        return transmit

    quiet = lambda *_: None  # noqa: E731
    players = [Player(link(1), True, random.Random(seed * 2), clock,
                      out=quiet),
               Player(link(0), False, random.Random(seed * 2 + 1), clock,
                      out=quiet)]
    for p in players:
        p.start()
    while clock.now < 3600:
        if all(p.finished() for p in players):
            break
        for item in sorted(queue):
            if item[0] <= clock.now:
                queue.remove(item)
                players[item[1]].on_datagram(item[2])
        try:
            for p in players:
                if not p.finished():
                    p.tick()
        except PeerGone:
            return None
        clock.now += 0.001
    results = sorted(p.result for p in players)
    if results != ["lost", "won"]:
        print(f"  game at {loss:.0%} loss: results {results}")
        return None
    s = [p.stats() for p in players]
    print(f"  game at {loss:.0%} loss (seed {seed}): "
          f"{s[0]['shots']}+{s[1]['shots']} shots, "
          f"{s[0].get('resends', 0) + s[1].get('resends', 0)} resends, "
          f"{clock.now:.1f} s")
    return s


def main():
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--listen", type=int, metavar="PORT", default=4390,
                      help="wait for a HELLO on PORT (default 4390)")
    mode.add_argument("--connect", metavar="HOST:PORT",
                      help="send HELLO to HOST:PORT (we're player 1)")
    ap.add_argument("--port", type=int, default=0,
                    help="local port with --connect (default: any)")
    ap.add_argument("--drop", type=float, default=0.0, metavar="P",
                    help="drop this fraction of received datagrams")
    ap.add_argument("--coords", choices=["zero", "letter1"],
                    default="zero",
                    help="FIRE 1 6 (zero, the game's, default) or FIRE B 7")
    ap.add_argument("--interactive", action="store_true",
                    help="you aim: fire B7, board, quit")
    ap.add_argument("--seed", type=int, help="for a repeatable game")
    ap.add_argument("--timeout", type=float, default=0,
                    help="give up after this many seconds (0: never)")
    ap.add_argument("--resend-ms", type=int, default=500,
                    help=argparse.SUPPRESS)  # tests only: faster games
    ap.add_argument("-v", "--verbose", action="store_true",
                    help="print every datagram and the boards")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    global RESEND_S, LINGER_S
    RESEND_S = args.resend_ms / 1000
    LINGER_S = 6 * RESEND_S
    if args.self_test:
        return self_test()
    return run(args)


if __name__ == "__main__":
    sys.exit(main())
