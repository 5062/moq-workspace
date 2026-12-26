#!/usr/bin/env bash
# Usage: run.sh <worktree> <fast|w8>:<off|9|1000>:<subscribers>:<flat|kf>:<round>... ; one binary, untraced, 15 s warm-up. acks.txt holds the subscriber host's NIC packet counts over about 14 s inside the measured 20.
cd "$1"; shift; source /home/USER/moq-workspace/.envrc.local; export MOQ_TRACE_SUDO_PASSWORD
A=/home/USER/moq-workspace/artifacts; U=$A/e2e-ack-2026-12-23-setup
cp $U/moq-dev-moq-dpdk-bf3-*.toml profiles/; trap 'for p in $U/moq-dev-moq-dpdk-bf3-*.toml; do rm -f profiles/$(basename $p); done' EXIT
for x in "$@"; do IFS=: read v t s k n <<< "$x"; O=$A/e2e-ack-2026-12-23-bf3-$v-ack$t-$k-s$s-$n-notrace
[ $k = kf ] && z="--object-size 12603 --keyframe-size 126030" || z=
timeout 90 ssh -o BatchMode=yes USER@winterfell01 'c(){ echo "$(awk "{print \$1}" /proc/uptime) $(cat /sys/class/net/ens2f0np0/statistics/{tx_packets,rx_packets,tx_bytes,rx_out_of_buffer} 2>/dev/null | tr "\n" " ")"; }; for i in $(seq 400); do pgrep -x moq-bench >/dev/null && break; sleep 0.1; done; sleep 18; c; sleep 14; c' > $O.acks 2>&1 & q=$!
timeout 300 nix develop --command moq-trace bench --relay moq-dev-moq-dpdk-bf3-$v-ack$t --hosts $U/hosts-nobuild.toml --no-trace --monitor-peers --subscribers $s $z --warmup-seconds 15 --output $O > $O.log 2>&1; r=$?
echo "== $(basename $O) exit $r $(date +%T)"; [ $r = 0 ] || { tail -8 $O.log; exit 1; }
wait $q; mv $O.acks $O/acks.txt
done; echo all done
