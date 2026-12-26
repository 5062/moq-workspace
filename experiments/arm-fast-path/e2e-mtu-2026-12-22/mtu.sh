#!/usr/bin/env bash
# Both relays with 1,200-byte and discovered packet sizes, interleaved. No packet capture.
cd "$1"; S=$2; shift 2; source /home/USER/moq-workspace/.envrc.local; export MOQ_TRACE_SUDO_PASSWORD
A=/home/USER/moq-workspace/artifacts; H=/home/USER/moq-workspace/experiments/hosts-bf3-colocated.toml; h=USER@winterfell01
count() { ssh -o BatchMode=yes $h 'cat /sys/class/net/ens2f0np0/statistics/rx_packets /sys/class/net/ens2f0np0/statistics/rx_bytes' | tr '\n' ' '; }
for n in "$@"; do for v in "baseline bf3" "baseline-mtu bf3-mtu" "fast8 bf3-fast" "fast8-mtu bf3-fast-mtu"; do set -- $v; O=$A/e2e-mtu-2026-12-22-bf3-$1-$n-notrace
b=$(count); timeout 900 nix develop --command just bench --relay moq-dev-moq-dpdk-$2 --hosts $H --subscribers 400 --no-trace --monitor-peers --output $O > $O.log 2>&1; r=$?; a=$(count)
echo "$b$a" > $S/count; read p0 b0 p1 b1 < $S/count; echo "== $1-$n exit $r mean frame $(( (b1-b0)/(p1-p0) )) packets $((p1-p0))"; [ $r = 0 ] || { tail -4 $O.log; exit $r; }
done; done; echo all done
