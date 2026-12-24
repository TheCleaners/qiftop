#!/usr/bin/env python3
"""How often does the BSD backend name the owner of a short-lived connection?

Run as root on the BSD host, against a TCP+UDP echo peer on ANOTHER host
(tests/integration/bsd/echo-peer.py):

    measure.py <flow-probe> <short-client> <peer-ip> <peer-port> [count] [gap_ms]

gap_ms is the mean pause between clients (default 25). For each kind of client and each lifetime it reports
("serve" = a forked child that accepted one incoming connection):
  seen   the flow was captured at all
  named  some snapshot carried the right pid
  kept   the LAST snapshot, seconds after the process exited, still did
  wrong  a snapshot blamed another pid
"""
import collections
import os
import random
import socket
import subprocess
import sys
import threading
import time

probe, client, peer, port = sys.argv[1:5]
count = int(sys.argv[5]) if len(sys.argv) > 5 else 40
gap = float(sys.argv[6]) / 1000 if len(sys.argv) > 6 else 0.025
SERVE = 17008
KINDS = ("tcp", "udp", "sendto", "serve")
HOLDS = (0, 5, 20, 100, 500)
PROTO = {"tcp": 6, "udp": 17, "sendto": 17, "serve": 6}

snaps = []                      # list of {(proto, lport, rport): pid}
p = subprocess.Popen([probe], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)


def reader():
    cur = {}
    for line in p.stdout:
        if line == ".\n":
            snaps.append(cur)
            cur = {}
            continue
        proto, lport, rport, pid = line.split()[:4]
        if rport == port or int(lport) == SERVE:
            cur[(int(proto), int(lport), int(rport))] = int(pid)


threading.Thread(target=reader, daemon=True).start()
while not snaps:
    time.sleep(0.05)
    if p.poll() is not None:
        sys.exit("probe exited")

runs = []                       # (kind, hold, pid, lport, rport)
jobs = [(k, h) for k in KINDS for h in HOLDS for _ in range(count)]
random.Random(1).shuffle(jobs)
failed = 0
live = []


def reap(block):
    global failed
    for job in live[:]:
        kind, hold, proc = job
        if not block and proc.poll() is None:
            continue
        out = proc.communicate()[0].split()
        live.remove(job)
        if proc.returncode or len(out) != 2:
            failed += 1
        else:
            pid, lport = map(int, out)
            runs.append((kind, hold, pid, lport, int(port)))


# Incoming connections: this process listens, and a forked child per connection
# accept()s, answers and exits.
listener = socket.create_server(("", SERVE), backlog=128)
ctl = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
children = []                   # (hold, pid, read end)
unreaped = set()


def reap_children(block):
    # Zombies would pile up in the process table and slow down what we measure.
    for pid in list(unreaped):
        if os.waitpid(pid, 0 if block else os.WNOHANG)[0]:
            unreaped.discard(pid)


def serve(hold):
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:
        c, addr = listener.accept()
        c.recv(1)
        time.sleep(hold / 1000)
        c.sendall(b"x")
        os.write(w, str(addr[1]).encode())
        os._exit(0)
    os.close(w)
    children.append((hold, pid, r))
    unreaped.add(pid)
    ctl.sendto(b"connect %d" % SERVE, (peer, int(port)))


t0 = time.time()
for kind, hold in jobs:
    reap_children(False)
    if kind == "serve":
        serve(hold)
        time.sleep(random.uniform(0.2, 1.8) * gap)
        continue
    live.append((kind, hold, subprocess.Popen(
        [client, kind, peer, port, str(hold)], stdout=subprocess.PIPE, text=True)))
    time.sleep(random.uniform(0.2, 1.8) * gap)
    reap(False)
reap(True)
reap_children(True)
for hold, pid, r in children:
    runs.append(("serve", hold, pid, SERVE, int(os.read(r, 16) or 0)))
time.sleep(3.2)                 # let every process be long gone
history = list(snaps)
p.stdin.close()
p.wait(10)
last = history[-1]

# Clients that happened to get the same port share one flow: can't be judged.
uses = collections.Counter((PROTO[k], l, r) for k, _, _, l, r in runs)

score = collections.defaultdict(collections.Counter)
for kind, hold, pid, lport, rport in runs:
    key = (PROTO[kind], lport, rport)
    if uses[key] > 1:
        continue
    s = score[kind, hold]
    pids = [h[key] for h in history if key in h]
    s["n"] += 1
    s["seen"] += bool(pids)
    s["named"] += pid in pids
    s["kept"] += last.get(key) == pid
    # For "serve", the listening parent is a fair first answer, not a wrong one.
    ok = (0, pid, os.getpid()) if kind == "serve" else (0, pid)
    s["wrong"] += any(x not in ok for x in pids)

print(f"{len(runs)} clients in {time.time() - t0:.0f}s, {failed} failed")
print(f"{'kind':7}{'life ms':>8}{'seen':>7}{'named':>7}{'kept':>7}{'wrong':>7}")
for kind in KINDS:
    for hold in HOLDS:
        s = score[kind, hold]
        pct = "".join(f"{100 * s[k] / max(s['n'], 1):6.0f}%" for k in ("seen", "named", "kept", "wrong"))
        print(f"{kind:7}{hold:>8}{pct}")
