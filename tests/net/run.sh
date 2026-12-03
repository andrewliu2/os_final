#!/usr/bin/env bash
# Host tests for Part 2 (no QEMU, no kernel toolchain needed):
#
#   1. kernel/net (ARP, IPv4, ICMP, UDP, checksums) compiled with the host
#      compiler against fakes of the driver and the socket layer, in all
#      three address modes; every frame it sends goes to a pcap, and
#      tcpdump -vv (if installed) checks each one's checksums on its own.
#   2. user/net/rdt.c (sequence numbers, ACKs, resends) as a state machine.
#   3. The Python player's own tests, then two Python players and a C rdt
#      peer playing whole games over real UDP sockets with 20% loss.
#
#   tests/net/run.sh            (from anywhere)
#   KEEP=1 tests/net/run.sh     (keep the pcaps and logs: prints where)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"
OUT="$(mktemp -d "${TMPDIR:-/tmp}/nettest.XXXXXX")"
if [ -z "${KEEP:-}" ]; then
  trap 'rm -rf "$OUT"' EXIT
fi

CXX="${CXX:-c++}"
CC="${CC:-cc}"
PYTHON="${PYTHON:-python3}"
# AddressSanitizer is broken on some macOS setups; UBSan works everywhere.
SAN="${SAN:--fsanitize=undefined -fno-sanitize-recover=undefined}"

echo "== kernel/net on the host"
"$CXX" -std=c++20 -O1 -g -Wall -Wextra -Werror $SAN \
  -Itests/net/shim -Ikernel \
  tests/net/test_net.cc kernel/net/checksum.cc kernel/net/arp.cc \
  kernel/net/ip.cc kernel/net/icmp.cc kernel/net/udp.cc \
  -o "$OUT/test_net"
for mode in vm1 vm2 slirp; do
  "$OUT/test_net" "$mode" "$OUT/$mode" | grep -E "FAIL|checks"
done

if command -v tcpdump > /dev/null; then
  echo "== tcpdump -vv on every frame kernel/net sent"
  for mode in vm1 vm2 slirp; do
    tcpdump -nn -vv -r "$OUT/$mode-sent.pcap" > "$OUT/$mode-sent.txt" 2> /dev/null
    frames=$(grep -c '^[0-9]' "$OUT/$mode-sent.txt" || true)
    udp=$(grep -c 'proto UDP' "$OUT/$mode-sent.txt" || true)
    udp_ok=$(grep -c 'udp sum ok' "$OUT/$mode-sent.txt" || true)
    bad=$(grep -ciE 'bad|wrong|\[\|' "$OUT/$mode-sent.txt" || true)
    echo "$mode: $frames frames, $udp_ok/$udp UDP checksums ok, $bad bad"
    if [ "$bad" != 0 ] || [ "$udp" != "$udp_ok" ]; then
      grep -iE 'bad|wrong|\[\|' "$OUT/$mode-sent.txt"
      exit 1
    fi
  done
else
  echo "(no tcpdump: skipping the independent checksum check)"
fi

echo "== user/net/rdt.c"
"$CC" -std=c11 -O1 -g -Wall -Wextra -Werror $SAN -Iuser/net \
  tests/net/test_rdt.c user/net/rdt.c -o "$OUT/test_rdt"
"$OUT/test_rdt"

echo "== tools/battleship_peer.py"
"$PYTHON" tools/battleship_peer.py --self-test

echo "== games over UDP with 20% loss: Python vs Python, then C rdt vs Python"
# resends every 50 ms here so the games take seconds (FULL=1: the real 500)
RESEND_MS=$([ -n "${FULL:-}" ] && echo 500 || echo 50)
"$CC" -std=c11 -O1 -g -Wall -Wextra -Werror $SAN -Iuser/net \
  -DRDT_RESEND_MS="$RESEND_MS" \
  tests/net/rdt_host_peer.c user/net/rdt.c -o "$OUT/rdt_host_peer"
OUT="$OUT" PYTHON="$PYTHON" "$PYTHON" tests/net/interop.py \
  "$OUT/rdt_host_peer"

echo "== all passed"
if [ -n "${KEEP:-}" ]; then
  echo "(pcaps and logs in $OUT)"
fi
