#!/usr/bin/env bash
# Usage: run.sh <worktree> <fast8|fast10|fast12|...>:<subscribers>:<kf|flat>:<round>... ; one untraced run each, 15 s warm-up. Stops at the first failure.
cd "$1"; shift; source /home/USER/moq-workspace/.envrc.local; export MOQ_TRACE_SUDO_PASSWORD
A=/home/USER/moq-workspace/artifacts; U=$A/e2e-pubwait-2026-12-23-setup
cp $U/moq-dev-moq-dpdk-bf3-*.toml profiles/; trap 'for p in $U/moq-dev-moq-dpdk-bf3-*.toml; do rm -f profiles/$(basename $p); done' EXIT
for t in "$@"; do IFS=: read v s k n <<< "$t"; O=$A/e2e-pubwait-2026-12-23-bf3-$v-$k-s$s-$n-notrace
p=moq-dev-moq-dpdk-bf3-$v; [ $v = fast8 ] && p=moq-dev-moq-dpdk-bf3-fast
[ $k = kf ] && z="--object-size 12603 --keyframe-size 126030" || z=
timeout 300 nix develop --command just bench --relay $p --hosts $U/hosts-nobuild.toml --no-trace --monitor-peers --subscribers $s $z --warmup-seconds 15 --output $O > $O.log 2>&1; r=$?
echo "== $(basename $O) exit $r $(date +%T)"; [ $r = 0 ] || { tail -8 $O.log; exit 1; }
done; echo all done
