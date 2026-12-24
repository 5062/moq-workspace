#!/usr/bin/env bash
# Put each subscriber of a bench behind its own slow link, on the subscribers' host:
#
#   sudo experiments/shape-links.sh DEV RELAY EVEN_MBPS ODD_MBPS
#
# Shapes only UDP from the address RELAY to ports 20480-22527, so run the bench with
# `--subscriber-port 20480` and up to 2,048 subscribers. Even ports, the summary's "even"
# connections, get EVEN_MBPS each, counted in Ethernet bytes without the checksum. A link
# queues 100 packets and drops the rest.
#
# The links last until end of input (Ctrl-D) or a signal. A line of input prints their
# counters, where "flows_plimit" is packets dropped at a full link queue. Receive offload
# on DEV is off meanwhile, because it would pass a burst through a link as one packet.
set -euo pipefail

[ $# = 4 ] || { sed -n '2,/^set/{/^#/p}' "$0"; exit 2; }
dev=$1 relay=$2 rates=("$3" "$4") links=(shape-even shape-odd)

undo=()
cleanup() {
  trap '' INT TERM HUP
  for ((i = ${#undo[@]} - 1; i >= 0; i--)); do ${undo[i]} || echo "failed to undo: ${undo[i]}" >&2; done
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# Fails if DEV already has an ingress qdisc, which is someone else's.
tc qdisc add dev "$dev" ingress
undo+=("tc qdisc del dev $dev ingress")
if ethtool -k "$dev" | grep -q '^generic-receive-offload: on'; then
  ethtool -K "$dev" gro off
  undo+=("ethtool -K $dev gro on")
fi
for parity in 0 1; do
  link=${links[parity]}
  ip link add "$link" type ifb
  undo+=("ip link del $link")
  ip link set "$link" up
  # A quantum of one packet, or a link would pass ten at once; and more hash buckets than
  # fq's default 1,024 for these flows, or some would share one link.
  tc qdisc add dev "$link" root fq maxrate "${rates[parity]}mbit" flow_limit 100 limit 204800 \
    quantum 1514 initial_quantum 1514 buckets 65536 orphan_mask 1048575
  # The mask covers the 2,048 ports from 20480 and the lowest bit.
  tc filter add dev "$dev" parent ffff: protocol ip u32 \
    match ip src "$relay/32" match ip protocol 17 0xff match ip dport $((20480 + parity)) 0xf801 \
    action mirred egress redirect dev "$link"
done

echo "links up: even ports ${rates[0]} Mbit/s, odd ports ${rates[1]} Mbit/s"
while read -r; do
  for link in "${links[@]}"; do tc -s qdisc show dev "$link"; done
done
