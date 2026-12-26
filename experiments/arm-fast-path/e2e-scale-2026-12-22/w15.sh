#!/usr/bin/env bash
# 1,600 subscribers with a long warm-up, and the subscriber host's drop counters each second.
# Stops at the first failed run. Counters go beside the output folder, which the bench must create itself.
cd "$1"; S=$2; source /home/USER/moq-workspace/.envrc.local; export MOQ_TRACE_SUDO_PASSWORD
A=/home/USER/moq-workspace/artifacts; H=/home/USER/moq-workspace/experiments/hosts-bf3-colocated.toml; h=USER@winterfell01
run() { v=$1; p=$2; shift 2; O=$A/e2e-scale-2026-12-22-bf3-$v-notrace
ssh -o BatchMode=yes $h 'timeout 420 bash -c '\''until pgrep -x moq-bench >/dev/null; do sleep 0.1; done; while pgrep -x moq-bench >/dev/null; do echo "$(date +%s.%N) $(awk "/^Udp: [0-9]/{print \$2,\$4,\$6}" /proc/net/snmp) $(ethtool -S ens2f0np0 | awk "\$1==\"rx_out_of_buffer:\"{print \$2}") $(cat /sys/class/net/ens2f0np0/statistics/rx_bytes)"; sleep 1; done'\''' > $O.counters.txt 2>&1 &
c=$!
timeout 420 nix develop --command just bench --relay moq-dev-moq-dpdk-$p --hosts $H --no-trace --monitor-peers --output $O "$@" > $O.log 2>&1; r=$?; echo "== $v exit $r $(date +%T)"
[ $r = 0 ] || { tail -8 $O.log; kill $c; exit 1; }
wait $c; }
run s1600-warm-baseline-w15-1 bf3-w15 --subscribers 1600 --warmup-seconds 15
run s1600-warm-baseline-2 bf3 --subscribers 1600 --warmup-seconds 15
run s1600-warm-baseline-w15-2 bf3-w15 --subscribers 1600 --warmup-seconds 15
echo all done
