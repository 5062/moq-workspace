#!/usr/bin/env bash
# Three objects of up to 64 QUIC packets, each fanned out to several connections by DPA threads
# that seal on the engine and send, headers already protected, each fed through a ring by a
# sender that stays up; the connections' stacks (the Quinn fork) only reserved the packet
# numbers, and their keys and stream IDs differ. Read by unmodified quinn-proto clients (quic-open/). On
# the BlueField-3 Arm side, after ./build.sh, from a tree laid out like the workspace:
# ../../deps/quinn-dpa-offload and ../../moq-trace. Arguments: a netdev of this card, its
# representor's port on mlx5_0 (rdma link), how many connections, and optionally which
# datagram, counted over all of them, to withhold from its client ("" for none), and IP:PORT
# on another machine for the odd-numbered connections' copies to go to, where
#   python3 reflect.py IP PORT CONNECTIONS THIS_NETDEVS_IP 4443
# is already running and sends them back. Or the word "remote" there: then no client is in
# this process. The servers wait on this netdev's address for the clients to connect, which
# are the same program on another machine, built there the same way and started after this:
#   quic-open/target/release/quic-open ITS_IP conns=CONNECTIONS [drop=N] [bytes=N] client THIS_NETDEVS_IP
# Then how many DPA threads send (1 if left out), or armN for N Arm cores instead; a
# connection always has the same one. Last,
# an object's length in bytes, 1 to 75712 (64 packets), which the clients elsewhere need too.
set -eu
cd "$(dirname "$0")"
netdev=${1:-enp3s0f0s0} ib_port=${2:-18} conns=${3:-4} drop=${4:-} far=${5:-} threads=${6:-1} bytes=${7:-}
ip=$(ip -4 -br addr show "$netdev" | awk '{sub("/.*", "", $3); print $3}')
C="+net_raw,+net_admin,+sys_rawio" # the harness's receive buffer, and the sender it starts
# The sender reads the far machine's MAC from the neighbour table: a datagram puts it there,
# as the clients' own do with "remote".
case "$far" in
remote | "") ;;
*) echo > "/dev/udp/${far%:*}/9" && far="far=$far" ;;
esac
nix develop ~/moq-workspace --command cargo build --quiet --release --manifest-path quic-open/Cargo.toml
"$HOME/moq-caps/setpriv" --inh-caps $C --ambient-caps $C -- quic-open/target/release/quic-open "$ip" \
	conns="$conns" ${drop:+drop=$drop} ${bytes:+bytes=$bytes} $far build/mmo_bench mlx5_0 gather 64 1280 "quic=$threads" "$netdev" "$ib_port"
