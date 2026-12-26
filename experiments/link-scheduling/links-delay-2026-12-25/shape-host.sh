#!/usr/bin/env bash
# Put each subscriber of a bench behind its own slow link, on the subscribers' host:
#
#   sudo experiments/shape-links.sh DEV RELAY EVEN_MBPS ODD_MBPS
#
# Shapes only UDP from the address RELAY to ports 20480-22527, so run the bench with
# `--subscriber-port 20480` and up to 2,048 subscribers. Even ports, the summary's "even"
# connections, get EVEN_MBPS each, counted in Ethernet bytes without the checksum. A link
# queues 100 packets and drops the rest. Rates are 1 to 1000, or 0 for no limit, which
# still takes the packets through the links.
#
# The links last until end of input (Ctrl-D) or a signal. The input line "EVEN_MBPS
# ODD_MBPS" changes their rates, and an empty one prints how much the even and the odd
# links have sent and dropped since the start. Meanwhile DEV has receive offload off,
# because it would pass a burst through a link as one packet, and its longest receive
# ring, because without offload the default one overflows at 1,600 subscribers.
set -euo pipefail

rate='(0|[1-9][0-9]{0,2}|1000)'
[ $# = 4 ] && [[ "$3 $4" =~ ^$rate\ $rate$ ]] || { sed -n '2,/^set/{/^#/p}' "$0"; exit 2; }
dev=$1 relay=$2 links=(shape-even shape-odd)
# Each queue is served on one CPU, and one cannot carry 1,600 subscribers. The kernel
# picks a packet's queue by the one it arrived on, so a flow stays on its own.
queues=64

undo=()
cleanup() {
  trap '' INT TERM HUP
  for ((i = ${#undo[@]} - 1; i >= 0; i--)); do ${undo[i]} || echo "failed to undo: ${undo[i]}" >&2; done
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

set_rates() { # add|change EVEN ODD
  local parity q rate pace
  for parity in 0 1; do
    rate=$2; [ $parity = 0 ] || rate=$3
    pace="pacing maxrate ${rate}mbit"; [ "$rate" != 0 ] || pace=nopacing
    # A quantum of one packet, or a link would pass ten at once; and a hash wider than
    # fq's default 1,024 for these flows, or some would share one link.
    for ((q = 1; q <= queues; q++)); do
      echo "qdisc $1 dev ${links[parity]} parent 1:$(printf %x $q) fq $pace flow_limit 100" \
        "limit 204800 quantum 1514 initial_quantum 1514 orphan_mask 1048575"
    done
  done | tc -batch -
  echo "links up: even ports $2 Mbit/s, odd ports $3 Mbit/s"
}

# Fails if DEV already has an ingress qdisc, which is someone else's.
tc qdisc add dev "$dev" ingress
undo+=("tc qdisc del dev $dev ingress")
if ethtool -k "$dev" | grep -q '^generic-receive-offload: on'; then
  ethtool -K "$dev" gro off
  undo+=("ethtool -K $dev gro on")
fi
# The maximum comes first, then the current size. A virtual device has neither.
mapfile -t ring < <(ethtool -g "$dev" 2>/dev/null | awk '$1 == "RX:" {print $2}')
if [ "${#ring[@]}" = 2 ] && [ "${ring[0]}" != "${ring[1]}" ]; then
  ethtool -G "$dev" rx "${ring[0]}"
  undo+=("ethtool -G $dev rx ${ring[1]}")
fi
if ! [ -d /sys/module/ifb ]; then
  modprobe ifb numifbs=0
  undo+=("modprobe -r ifb")
fi
for link in "${links[@]}"; do
  ip link add "$link" numtxqueues $queues type ifb
  undo+=("ip link del $link")
  # ifb's own queue holds 32 packets by default. A keyframe's burst fills it, and the rest
  # then waits in the link's queue and overflows that, whatever the link's rate.
  ip link set "$link" up txqueuelen 10000
  tc qdisc add dev "$link" root handle 1: mq
done
set_rates add "$3" "$4"
for parity in 0 1; do
  # The mask covers the 2,048 ports from 20480 and the lowest bit.
  tc filter add dev "$dev" parent ffff: protocol ip u32 \
    match ip src "$relay/32" match ip protocol 17 0xff match ip dport $((20480 + parity)) 0xf801 \
    action mirred egress redirect dev "${links[parity]}"
done

while read -r line; do
  if [[ $line =~ ^$rate\ $rate$ ]]; then
    set_rates change "${BASH_REMATCH[1]}" "${BASH_REMATCH[2]}"
  elif [[ $line =~ ^gro\ (on|off)$ ]]; then
    ethtool -K "$dev" gro "${BASH_REMATCH[1]}"; echo "$line set"
  elif [[ $line =~ ^qlen\ ([1-9][0-9]{0,4})$ ]]; then
    for link in "${links[@]}"; do ip link set "$link" txqueuelen "${BASH_REMATCH[1]}"; done; echo "$line set"
  elif [[ $line =~ ^flow\ ([1-9][0-9]{0,4})$ ]]; then
    for link in "${links[@]}"; do for ((q = 1; q <= queues; q++)); do
      echo "qdisc change dev $link parent 1:$(printf %x $q) fq flow_limit ${BASH_REMATCH[1]}"; done; done | tc -batch - && echo "$line set"
  elif [ -z "$line" ]; then
    for link in "${links[@]}"; do echo "$link:" $(tc -s qdisc show dev "$link" root | grep -A1 'qdisc mq' | grep Sent); done
  else
    echo "not two rates: $line" >&2
  fi
done
