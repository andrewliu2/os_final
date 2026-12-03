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
| `e1000.{h,cc}` | **Part 1:** the Intel e1000 driver: PCI, rings, `eth_send`, `e1000_mac`, the receive task, the frame-drop switch (see below) |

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
- **Part 1:** `kernel_main` calls `e1000_init()` and then `net_init()`.
  The driver's receive task calls `arp_receive`/`ip_receive` with no driver
  lock held. The weak stubs (`stubs.cc`) are gone: without a card,
  `eth_send` returns `-ENODEV` and `e1000_mac()` is all zeros, as before.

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

## Part 1: the driver, and running two VMs

`kernel/net/e1000.cc` drives QEMU's `-device e1000` (Intel 82540EM, PCI
8086:100E):

1. `PCI::find`, map BAR 0 (128 KB of registers) with `VMM::map_device`,
   turn on memory decoding and bus mastering (DMA) in the PCI command
   register.
2. Reset (`CTRL.RST`), mask every interrupt, set link up, read the MAC from
   `RAL0`/`RAH0` (the EEPROM if those are empty).
3. Two rings of 32 descriptors, each pointing at a 2 KB buffer in a page from
   `physMem`. The card moves each ring's head, the driver only its tail.
4. **No interrupts:** the kernel has no IOAPIC or MSI setup, so a task
   (`rx_task`) polls the receive ring and yields between polls. It stops
   when init exits (`e1000_stop`, from `kernel_main`), so the event loop can
   still finish and shut down; `e1000_stop` prints the driver's counters.
5. `eth_send` copies the frame into the next transmit buffer, under a spin
   lock, and moves the tail. A full ring returns `-ENOBUFS`.

No card (every ordinary test): `e1000_init` prints `e1000: no card` and
nothing else changes.

**Syscalls (ours, not Linux's):** `getmac(mac)` (1000) and
`net_drop(percent)` (1001, `-1` only reads it), in `syscall/netdev.cc`, with
libc wrappers in `unistd.h`.

**Dropping frames on purpose:** the driver throws away `NET_DROP_PERCENT`%
of received frames (default 0), to show the game's resends.

**The Battleship disk, `bship.dir`:** `/sbin/init` (`src/launch.c`) reads
the MAC: `..:01` runs `/bin/battleship 0.0.0.0` (player 1 waits),
`..:02` runs `/bin/battleship 10.0.0.1` (player 2 calls), anything else
plays the host at 10.0.2.2. Both binaries are committed; `make -C bship.dir`
rebuilds them. `make bship.test` checks the no-card path.

**Running it** (on a lab machine; the course QEMU there has the `socket`
backend but not `user`, so `tools/run_usernet` doesn't run there):

    tools/run_battleship                # both VMs side by side in tmux
    tools/run_battleship --drop 20      # each driver drops 20% of frames
    tools/run_battleship --ping 10      # each kernel pings the other at boot

Or by hand, in two terminals, player 1 first: `tools/run_vm bship 1`,
`tools/run_vm bship 2`. Kernel logs go to `build/bship.p1.debug` and
`build/bship.p2.debug`, every frame to `build/bship.p1.pcap` and
`build/bship.p2.pcap` (open them in Wireshark).

Tested on brazilianite (scripted input, both VMs on one machine):
- Both VMs come up, ARP resolves, 5/5 pings each way (the first about
  20 ms with the ARP lookup, then about 0.1 ms).
- No loss: a full 33-shot game, and both sides agree on the winner.
- 20% loss on both sides: all 33 shots arrive and both consoles show the
  same shots in the same order, but player 1 printed "Your turn" instead of
  "Winner: peer" after its last ship sank (the game's end-of-game logic, not
  the network).
- Known issue: after `quit` the game's process never finishes exiting, so
  init never exits and QEMU has to be stopped with ^c. It happens with the
  receive task turned off too, so it isn't the driver.

