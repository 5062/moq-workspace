#!/usr/bin/env bash
# Usage: run.sh <worktree> <w8|w10|w12|fast8>:<subscribers>:<flat|kf>:<round>[:build]... ; untraced runs, 15 s warm-up. A collapsed relay is a result; a failed bench stops the list.
cd "$1"; shift; source /home/USER/moq-workspace/.envrc.local; export MOQ_TRACE_SUDO_PASSWORD
A=/home/USER/moq-workspace/artifacts; U=$A/e2e-recv-2026-12-23-setup
cp $U/moq-dev-moq-dpdk-bf3-*.toml profiles/; trap 'for p in $U/moq-dev-moq-dpdk-bf3-*.toml; do rm -f profiles/$(basename $p); done' EXIT
for t in "$@"; do IFS=: read v s k n b <<< "$t"; O=$A/e2e-recv-2026-12-23-bf3-$v-$k-s$s-$n-notrace
case $v in fast8) p=moq-dev-moq-dpdk-bf3-fast;; w8) p=moq-dev-moq-dpdk-bf3;; *) p=moq-dev-moq-dpdk-bf3-$v;; esac
[ $k = kf ] && z="--object-size 12603 --keyframe-size 126030" || z=
[ "$b" = build ] && H=/home/USER/moq-workspace/experiments/hosts-bf3-colocated.toml || H=$U/hosts-nobuild.toml
timeout 900 nix develop --command moq-trace bench --relay $p --hosts $H --no-trace --monitor-peers --subscribers $s $z --warmup-seconds 15 --output $O > $O.log 2>&1; r=$?
echo "== $(basename $O) exit $r $(date +%T)"; [ $r = 0 ] || { tail -8 $O.log; exit 1; }
done; echo all done
