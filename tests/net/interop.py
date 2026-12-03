#!/usr/bin/env python3
"""Whole games over real UDP sockets on this machine, with 20% loss:

  1. tools/battleship_peer.py against itself (listener vs connector)
  2. tests/net/rdt_host_peer (C, user/net/rdt.c) against the Python player

  interop.py <path to rdt_host_peer>

Resends every 50 ms instead of 500 to keep it quick (both sides built or
started that way); FULL=1 uses the real 500 ms.
"""

import json
import os
import socket
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))))
PEER = os.path.join(ROOT, "tools", "battleship_peer.py")
PYTHON = os.environ.get("PYTHON", sys.executable)
RESEND_MS = 500 if os.environ.get("FULL") else 50
DROP = "0.2"


def free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def python_peer(*args):
    return subprocess.Popen(
        [PYTHON, PEER, "--resend-ms", str(RESEND_MS), "--timeout", "600",
         "--drop", DROP, *args],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)


def stats_of(output):
    for line in output.splitlines():
        if line.startswith("STATS "):
            return json.loads(line[6:])
    return None


def finish(name, proc):
    out, _ = proc.communicate(timeout=900)
    stats = stats_of(out) if out else None
    if proc.returncode != 0 or stats is None:
        print(f"{name} failed (exit {proc.returncode}):\n{out}")
        sys.exit(1)
    return out, stats


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    c_peer = sys.argv[1]

    # 1. Python vs Python
    port = free_port()
    listener = python_peer("--listen", str(port), "--seed", "11")
    connector = python_peer("--connect", f"127.0.0.1:{port}", "--seed", "12")
    _, a = finish("python listener", listener)
    _, b = finish("python connector", connector)
    if sorted([a["result"], b["result"]]) != ["lost", "won"]:
        print(f"results: {a['result']} and {b['result']}")
        return 1
    messages = a.get("sent", 0) + b.get("sent", 0)
    resends = a.get("resends", 0) + b.get("resends", 0)
    print(f"python vs python: {a['shots']}+{b['shots']} shots, "
          f"{messages} messages, {resends} resends "
          f"({resends / messages:.2f} per message) at {float(DROP):.0%} loss")

    # 2. C (rdt.c) vs Python
    port = free_port()
    listener = python_peer("--listen", str(port), "--seed", "13")
    c = subprocess.run([c_peer, str(port), DROP, "7"], capture_output=True,
                       text=True, timeout=900)
    _, p = finish("python listener", listener)
    if c.returncode != 0:
        print(f"C peer failed (exit {c.returncode}):\n{c.stdout}{c.stderr}")
        return 1
    if p["result"] != "lost":
        print(f"python result: {p['result']}")
        return 1
    print(c.stdout.strip())
    print(f"python vs C: python {p['result']} after {p['shots']} shots, "
          f"{p.get('resends', 0)} resends, {p.get('duplicates', 0)} "
          f"duplicates")
    return 0


if __name__ == "__main__":
    sys.exit(main())
