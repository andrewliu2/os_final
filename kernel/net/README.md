# Part 2: the protocol stack (ARP, IPv4, ICMP, UDP)

The interface between the three parts is `kernel/net/net.h`. Read its
comments before wiring anything to it.

| File | What it does |
|---|---|
| `net.h` | The interface: `eth_send`/`e1000_mac` (Part 1), `arp_receive`/`ip_receive`/`net_init` (called by Part 1), `udp_send`/`net_local_ip`/`net_peer_ip` (called by Part 3), `udp_deliver` (Part 3) |
| `checksum.*` | Internet checksum (RFC 1071), byte-order safe |
| `arp.cc` | ARP request/reply, a 16-entry cache, and a queue of packets waiting for a reply |
| `ip.cc` | IPv4 in/out, choosing addresses from the MAC, routing, loopback |
| `icmp.cc` | Echo replies (ping), and echo requests for the ping test |
| `udp.cc` | UDP in/out with the pseudo-header checksum |
| `tasks.cc` | Kernel-only parts: clock, async loopback delivery, the ping test |
| `stubs.cc` | Weak placeholders for the Part 1 functions, so the kernel links before the driver is merged. Delete each one once its real version lands (see the Part 1 note below) |

Also part of Part 2:
- `user/net/rdt.{h,c}`: sequence numbers, ACKs, and resends (500 ms, 20 tries)
- `user/net/rdt_conn.{h,c}`: the same over a socket, for the game
- `kernel/syscall/clock.cc`: `clock_gettime` (228), which the resend timer needs
- `tools/battleship_peer.py`: the host player
- `tools/run_usernet`: boots a test with an e1000 on QEMU user networking
- `tests/net/`: host tests

## Contract points that matter

- IP addresses and ports cross the interface in **host order**
  (10.0.0.2 = `0x0A000002`). Only the stack touches network byte order.
- `buf`/`len` for `arp_receive`/`ip_receive` is the **Ethernet payload**
  (after the 14-byte header). Padding from short frames is fine, since IP
  trims to its total length. `eth_send` takes the payload and the driver adds
  the header.
- `udp_send` takes a **kernel** buffer (copy from user space first). It
  returns `len` or `-errno` and never blocks. If it has to wait for ARP, the
  datagram is queued and sent when the reply arrives.
- `udp_send` to our own address or 127.x is looped back. `udp_deliver` is
  then called later from a separate task, never from inside `udp_send`, so
  holding a socket lock across `udp_send` can't deadlock. That makes Part
  3's loopback testing work without a stub.
- **Part 3:** `syscall/socket.cc` defines `udp_deliver` and includes
  `net/net.h`. There's no weak `udp_deliver` stub any more, so if that
  definition's parameters ever stop matching `net.h` (C++ would treat it as
  a different function), the kernel fails to link instead of quietly
  dropping every datagram.
- **Part 1:** call `net_init()` once the card is up. It prints the chosen
  address, and starts the ping test if one was compiled in. The stack also
  initializes itself on first use. Never call into the stack with a driver
  lock held that `eth_send` also takes. Include `net/net.h` in the driver,
  and delete the `eth_send`/`e1000_mac` stubs from `stubs.cc` when the
  driver lands, for the same reason as `udp_deliver`.

## Addresses (no DHCP)

| MAC ends in | Our IP | Peer | Gateway | Setup |
|---|---|---|---|---|
| `:01` | 10.0.0.1 | 10.0.0.2 | none | two VMs, socket netdev |
| `:02` | 10.0.0.2 | 10.0.0.1 | none | two VMs, socket netdev |
| anything else | 10.0.2.15 | 10.0.2.2 | 10.0.2.2 | QEMU user networking (10.0.2.2 is the host) |

## The game's wire format

This matches `user/battleship/game.c`. `rdt.c` and `battleship_peer.py`
follow it.

**Status:** `game.c` doesn't use `rdt_conn` yet. It sends each message
once, never sends ACKs, ignores the ones it gets, and doesn't enforce turns.
That's fine between two copies of `game.c` with no loss. But a lost datagram
is gone for good, and the Python player can't play it: the Python player
waits for an ACK of its `START` that never comes, and gives up after 20
tries (10 s).

The format:

- Each datagram is one line, `<seq> <TYPE> <args>`. Each side's seq counts
  up from 1.
- An ACK is `0 ACK <seq>`. ACKs carry seq 0 and are never ACKed themselves.
- Each side sends `HELLO` when it starts, and the other answers `START`.
- `FIRE 1 6`: row and column are both 0–9, so this is the console's
  `fire B7`. (`battleship_peer.py --coords letter1` switches to `FIRE B 7`.)
- `RESULT 1 6 HIT|MISS|SUNK [ship]`, with ship names `carrier battleship
  cruiser submarine destroyer`.
- The player whose last ship sinks sends `RESULT ... SUNK ...` and then
  `GAMEOVER peer`, meaning "you won".
- After the game, keep receiving for a few seconds. If your ACK of their
  GAMEOVER was lost, they're still resending it.
- A `1 HELLO` arriving after later messages means the peer restarted, so
  the receiver starts over. That lets the Python player restart without
  rebooting the VM.

`rdt_conn_poll` is the network thread's loop. It returns each new message
once, ACKs everything, and resends on time:

```c
struct rdt_conn c;
rdt_conn_open(&c, GAME_PORT, peer_ip, GAME_PORT); // peer_ip 0: whoever sends HELLO
rdt_conn_send(&c, "HELLO");                       // RDT_BUSY until the last one is ACKed
char msg[RDT_MAX_MSG];
int r = rdt_conn_poll(&c, msg, sizeof(msg), 50); // 1: msg is new; RDT_GAVE_UP: peer gone
```

To build it, add `user/net/rdt.c` and `user/net/rdt_conn.c` to the game's
sources and `-I.../user/net` to its flags. Neither file needs anything from
libc beyond `syscall`, `close`, `nanosleep` and `clock_gettime`.

## Testing

On any machine with a C/C++ compiler and Python 3 (no QEMU or kernel
toolchain needed):

    tests/net/run.sh

This runs:
1. The stack's own `.cc` files, compiled for the host against fakes of the
   driver and socket layer, in all three address modes (795 checks).
2. `tcpdump -vv` re-parsing every frame the stack sent, which independently
   confirms the IPv4/UDP/ICMP checksums.
3. `rdt.c` tests, including 100+100-message exchanges at 0/20/30% loss.
4. The Python player's self-test (whole games in simulated time).
5. Real UDP games on localhost at 20% loss: Python vs Python, and the C
   `rdt.c` vs Python.

In QEMU (needs Part 1's driver):
- **Ping between the VMs:** build with
  `make clean; UTCS_OPTS="-O3 -DNET_PING_AT_BOOT=10" make <test>`. After
  `net_init()`, each VM waits for the other to answer, then sends 10 timed
  pings and prints each RTT and min/avg/max to the debug console.
- **Against the host:** run `tools/run_usernet <test>`, then in another
  terminal `tools/battleship_peer.py --listen 4390 -v` (the guest sends
  HELLO) or `--connect 127.0.0.1:14390` (the host starts). Add `--drop 0.2`
  for loss. It ends with a `STATS {...}` line with the resend counts.
