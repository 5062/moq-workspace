#!/usr/bin/env bash
# Usage: scale.sh <worktree> <round>... ; every size on both relays, order alternating by round. Stops at the first failure.
cd "$1"; shift; source /home/USER/moq-workspace/.envrc.local; export MOQ_TRACE_SUDO_PASSWORD
A=/home/USER/moq-workspace/artifacts; H=$A/e2e-stage4-2026-12-22-setup/hosts-nobuild.toml
for n in "$@"; do
[ $((n%2)) = 1 ] && order="baseline:bf3-w15 fast8:bf3-fast" || order="fast8:bf3-fast baseline:bf3-w15"
for s in 100 200 400 800 1600; do for v in $order; do O=$A/e2e-stage4-2026-12-22-bf3-${v%%:*}-s$s-$n-notrace
timeout 240 nix develop --command just bench --relay moq-dev-moq-dpdk-${v#*:} --hosts $H --no-trace --monitor-peers --subscribers $s --warmup-seconds 15 --output $O > $O.log 2>&1; r=$?
echo "== $(basename $O) exit $r $(date +%T)"; [ $r = 0 ] || { tail -8 $O.log; exit 1; }
done; done; done; echo all done
