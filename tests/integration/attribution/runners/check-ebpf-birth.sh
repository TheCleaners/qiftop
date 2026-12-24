#!/usr/bin/env bash
#
# check-ebpf-birth.sh — does the running systemd agent name processes that are
# already dead? Called by run-systemd-dbus.sh once the agent is up and
# advertises birth-attribution. Needs root (sudo), python3 and iproute2.
#
# Offline: traffic goes to a peer in a throwaway network namespace over a veth
# pair. Every client runs for milliseconds and is gone before the agent is
# queried, so sock_diag cannot find it; only the eBPF birth can. The check
# asserts the pid is dead, or it would prove nothing.
#
# Each process has its own name (a copy of python3), since comm is what the
# agent reports. The container case is skipped when QIFTOP_BIRTH_IMAGE is unset.
#
# Exit: 0 = all named, 1 = at least one missed, 70 = harness error.

set -euo pipefail

readonly NS="qiftop-birth-$$"
readonly VETH="qb$$"
readonly H4=10.203.77.1 P4=10.203.77.2 H6=fd00:7177::1 P6=fd00:7177::2
readonly BUS=org.qiftop.NetworkAgent1
readonly OBJ=/org/qiftop/NetworkAgent1/Connections
readonly IFC=org.qiftop.NetworkAgent1.Connections
readonly IMAGE="${QIFTOP_BIRTH_IMAGE:-}"
# How long after exit the flows must still be named (was lost at 30 s).
readonly LINGER_SECS="${QIFTOP_BIRTH_LINGER_SECS:-40}"

WORK="$(mktemp -d)"
cleanup() {
    [[ -n "${SERVER:-}" ]] && sudo kill "$SERVER" 2>/dev/null || true
    sudo ip netns pids "$NS" 2>/dev/null | xargs -r sudo kill 2>/dev/null || true
    sudo ip link del "$VETH" 2>/dev/null || true
    sudo ip netns del "$NS" 2>/dev/null || true
    rm -rf "$WORK"
}
trap cleanup EXIT
die() { echo "birth: $1" >&2; exit 70; }

sudo ip netns add "$NS" || die "cannot create a network namespace"
sudo ip link add "$VETH" type veth peer name eth0 netns "$NS"
sudo ip addr add "$H4/24" dev "$VETH"
sudo ip -6 addr add "$H6/64" dev "$VETH" nodad
sudo ip link set "$VETH" up
sudo ip -n "$NS" addr add "$P4/24" dev eth0
sudo ip -n "$NS" -6 addr add "$P6/64" dev eth0 nodad
sudo ip -n "$NS" link set eth0 up
sudo ip -n "$NS" link set lo up

# Peer: TCP + UDP echo on port 7000, both families. TCP is closed by the client.
cat >"$WORK/peer.py" <<'PY'
import socket, selectors
sel = selectors.DefaultSelector()
for kind in (socket.SOCK_STREAM, socket.SOCK_DGRAM):
    s = socket.socket(socket.AF_INET6, kind)
    s.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0)
    s.bind(("::", 7000))
    if kind == socket.SOCK_STREAM:
        s.listen(16)
    sel.register(s, selectors.EVENT_READ, kind)
while True:
    for key, _ in sel.select():
        s, kind = key.fileobj, key.data
        if kind == socket.SOCK_DGRAM:
            data, addr = s.recvfrom(2048)
            s.sendto(data, addr)
        elif kind == socket.SOCK_STREAM:
            c, _ = s.accept()
            sel.register(c, selectors.EVENT_READ, None)
        else:
            data = s.recv(2048)
            if data:
                s.sendall(data)
            else:
                sel.unregister(s)
                s.close()
PY

# client.py <mode> <host> <peer>: one flow, then exit. Prints "pid lport".
cat >"$WORK/client.py" <<'PY'
import os, socket, sys
mode, peer, lport = sys.argv[1], sys.argv[2], int(sys.argv[3])
fam = socket.AF_INET6 if ":" in peer else socket.AF_INET
if mode == "accept":                      # inbound: serve one connection
    s = socket.socket(fam, socket.SOCK_STREAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((peer, lport)); s.listen(1)
    open(sys.argv[4], "w").close()        # ready
    c, addr = s.accept()
    c.sendall(c.recv(64))
    print(os.getpid(), addr[1])
    sys.exit()
s = socket.socket(fam, socket.SOCK_STREAM if mode == "tcp" else socket.SOCK_DGRAM)
s.settimeout(5)
if lport:
    s.bind(("", lport))
if mode == "sendto":                      # never connect()ed
    for _ in range(3):
        s.sendto(b"x", (peer, 7000)); s.recvfrom(64)
else:
    s.connect((peer, 7000))
    for _ in range(3):
        s.send(b"x"); s.recv(64)
print(os.getpid(), s.getsockname()[1])
PY

PYBIN="$(readlink -f "$(command -v python3)")"
sudo ip netns exec "$NS" "$PYBIN" "$WORK/peer.py" >/dev/null 2>&1 &
SERVER=$!

for _ in $(seq 1 50); do
    timeout 1 bash -c "exec 3<>/dev/tcp/$P4/7000" 2>/dev/null && break
    sleep 0.1
done
timeout 1 bash -c "exec 3<>/dev/tcp/$P4/7000" 2>/dev/null || die "peer unreachable"

# expected: comm, pid, IANA proto, remote port|0, direction|-, container id|-
EXPECT="$WORK/expect"
: >"$EXPECT"
run_client() { # comm mode peer lport proto direction
    local comm=$1 out
    cp "$PYBIN" "$WORK/$comm"
    out="$(PYTHONHOME="$(python3 -c 'import sys; print(sys.prefix)')" \
           "$WORK/$comm" "$WORK/client.py" "$2" "$3" "$4")" || die "$comm failed"
    echo "$comm ${out%% *} $5 7000 $6 -" >>"$EXPECT"
}
# qb-tcp4 binds a port BELOW the ephemeral range so ports can't reveal the
# direction; only the witnessed connect() can. Random, so a rerun doesn't hit
# the previous run's TIME_WAIT.
run_client qb-tcp4   tcp    "$P4" $((10000 + RANDOM % 20000)) 6 1
run_client qb-tcp6   tcp    "$P6" 0    6  1
run_client qb-udp4   udp    "$P4" 0    17 -
run_client qb-udp6   udp    "$P6" 0    17 -
run_client qb-sendto4 sendto "$P4" 0   17 -
run_client qb-sendto6 sendto "$P6" 0   17 -

# Inbound, with a client port below the ephemeral range for the same reason.
cp "$PYBIN" "$WORK/qb-accept"
PYTHONHOME="$(python3 -c 'import sys; print(sys.prefix)')" \
    "$WORK/qb-accept" "$WORK/client.py" accept "$H4" 6500 "$WORK/ready" >"$WORK/acc" &
ACC=$!
for _ in $(seq 1 50); do [[ -e "$WORK/ready" ]] && break; sleep 0.1; done
sudo ip netns exec "$NS" "$PYBIN" -c "
import socket
s = socket.socket(); s.bind(('$P4', 6400)); s.connect(('$H4', 6500))
s.sendall(b'x'); s.recv(64)" || die "inbound client failed"
wait "$ACC" || die "qb-accept failed"
echo "qb-accept $(cut -d' ' -f1 "$WORK/acc") 6 6400 2 -" >>"$EXPECT"

# A container that lives for one connection and is then removed.
if [[ -n "$IMAGE" ]]; then
    docker run --rm --cidfile "$WORK/cid" "$IMAGE" \
        sh -c "echo x | nc -w 1 $P4 7000" >/dev/null || die "container client failed"
    echo "nc 0 6 7000 1 $(cut -c1-12 "$WORK/cid")" >>"$EXPECT"
fi

check() {
    sudo busctl --system call "$BUS" "$OBJ" "$IFC" SetDesiredIntervalMs u 500 >/dev/null
    sleep 1.5
    sudo busctl --system --json=short call "$BUS" "$OBJ" "$IFC" \
        GetConnections >"$WORK/snap.json"
    python3 - "$WORK/snap.json" "$EXPECT" "$P4" "$P6" <<'PY'
import json, os, sys
rows = json.load(open(sys.argv[1]))["data"][0]
peers = set(sys.argv[3:5])
bad = 0
for line in open(sys.argv[2]):
    comm, pid, proto, rport, direction, cid = line.split()
    if pid != "0" and os.path.exists(f"/proc/{pid}"):
        sys.exit(f"birth: {comm} (pid {pid}) is still alive; the check is void")
    # [0]proto [5]raddr [6]rport [12]direction [15]pid [17]comm [18]runtime [19]cid
    near = [c for c in rows if c[0] == int(proto) and c[5] in peers and c[6] == int(rport)]
    hits = [c for c in near if c[17] == comm and (cid != "-" or c[15] == int(pid))
            and (cid == "-" or c[19] == cid)]
    why = ""
    if not hits:
        why = "no matching row; candidates: " + str(
            [(c[2], c[3], c[12], c[15], c[17], c[18], c[19]) for c in near])
    elif direction != "-" and hits[0][12] != int(direction):
        why = f"direction {hits[0][12]}, expected {direction}"
    bad += bool(why)
    print(f"birth:   {'MISS' if why else 'ok  '} {comm:11}{' ' + why if why else ''}")
sys.exit(1 if bad else 0)
PY
}

echo "birth: right after the processes exited:"
check || { sleep 1; echo "birth: retrying once:"; check; } || exit 1
echo "birth: again ${LINGER_SECS}s later, with the agent polling:"
end=$((SECONDS + LINGER_SECS))
while ((SECONDS < end)); do
    sudo busctl --system call "$BUS" "$OBJ" "$IFC" SetDesiredIntervalMs u 500 >/dev/null
    sleep 3
done
# TCP only: conntrack itself drops a UDP exchange this brief after 30 s, while a
# closed TCP flow stays listed for 120 s.
awk '$3 == 6' "$EXPECT" >"$EXPECT.tcp" && mv "$EXPECT.tcp" "$EXPECT"
check || exit 1
echo "birth: PASS — every dead process was named by the agent"
