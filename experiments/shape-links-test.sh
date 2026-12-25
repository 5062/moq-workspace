#!/usr/bin/env bash
# Check shape-links.sh between two network namespaces: 1,600 bursts, each to a link of
# 1 or 2 Mbit/s, take the time their link needs. Needs passwordless sudo.
set -euo pipefail
script=$(dirname "$0")/shape-links.sh
a=shape-test-a b=shape-test-b
cleanup() {
  exec 3>&- || true
  wait || true
  sudo ip netns del $a 2>/dev/null || true
  sudo ip netns del $b 2>/dev/null || true
}
trap cleanup EXIT
sudo ip netns add $a
sudo ip netns add $b
sudo ip link add veth0 netns $a type veth peer name veth0 netns $b
sudo ip -n $a addr add 10.99.0.1/24 dev veth0
sudo ip -n $b addr add 10.99.0.2/24 dev veth0
sudo ip -n $a link set veth0 up
sudo ip -n $b link set veth0 up
sudo ip netns exec $b ethtool -K veth0 gro on

exec 3> >(sudo ip netns exec $b "$script" veth0 10.99.0.1 7 7)
for _ in $(seq 50); do sudo ip -n $b link show shape-odd up 2>/dev/null | grep -q . && break; sleep 0.1; done
printf "0 0\n100000 1\n1 2\n" >&3  # no limit, a rate it refuses, and the ones to check
sleep 0.5
sudo ip netns exec $b python3 - "$a" <<'P'
import resource, socket, struct, subprocess, sys, time

FLOWS, PACKETS, SIZE = 1600, 40, 1200
resource.setrlimit(resource.RLIMIT_NOFILE, (4096, 4096))
sockets = []
for port in [*range(20480, 20480 + FLOWS), 19999]:  # the last is outside the shaped ports
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, 35, 1)  # SO_TIMESTAMPNS
    s.bind(("10.99.0.2", port))
    sockets.append(s)
send = f"""
import socket
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
# SO_SNDBUFFORCE: over veth, packets queued in a link still count against their sender.
s.setsockopt(socket.SOL_SOCKET, 32, 1 << 29)
s.bind(("10.99.0.1", 4443))
for port in [*range(20480, 20480 + {FLOWS}), 19999]:
    for _ in range({PACKETS}):
        s.sendto(bytes({SIZE}), ("10.99.0.2", port))
"""
subprocess.run(["ip", "netns", "exec", sys.argv[1], "python3", "-c", send], check=True)
time.sleep(1.5)
spans = []
for s in sockets:
    s.setblocking(False)
    times = []
    try:
        while True:
            control = s.recvmsg(SIZE, 64)[1]
            sec, ns = struct.unpack("qq", control[0][2])
            times.append(sec * 1000 + ns / 1e6)
    except BlockingIOError:
        pass
    assert len(times) == PACKETS, f"{len(times)} packets arrived"
    spans.append(times[-1] - times[0])
unshaped = spans.pop()
for parity, mbps in ((0, 1), (1, 2)):
    want = (PACKETS - 1) * (SIZE + 42) * 8 / (mbps * 1000)
    got = spans[parity::2]
    print(f"{mbps} Mbit/s: {min(got):.1f} to {max(got):.1f} ms, expected {want:.1f}")
    assert want * 0.95 < min(got) and max(got) < want * 1.05
print(f"unshaped port: {unshaped:.1f} ms")
assert unshaped < 20
P
echo >&3
sleep 0.3
exec 3>&-
for _ in $(seq 50); do sudo ip -n $b link show shape-even >/dev/null 2>&1 || break; sleep 0.1; done
left=$(sudo ip -n $b link show type ifb; sudo ip netns exec $b tc qdisc show dev veth0 ingress)
[ -z "$left" ] || { echo "left behind: $left"; exit 1; }
sudo ip netns exec $b ethtool -k veth0 | grep '^generic-receive-offload: on'
echo ok
