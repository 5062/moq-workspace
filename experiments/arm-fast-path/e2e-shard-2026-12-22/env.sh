#!/usr/bin/env bash
# Usage: run.sh <worktree> <variant>:<subscribers>:<round>... ; one untraced run each, 15 s warm-up. Stops at the first failure.
cd "$1"; shift; source /home/USER/moq-workspace/.envrc.local; export MOQ_TRACE_SUDO_PASSWORD
A=/home/USER/moq-workspace/artifacts; U=$A/e2e-shard-2026-12-22-setup
cp $U/moq-dev-moq-dpdk-bf3-w10.toml profiles/; trap 'rm -f profiles/moq-dev-moq-dpdk-bf3-w10.toml' EXIT
declare -A P=([w8]=moq-dev-moq-dpdk-bf3 [w10]=moq-dev-moq-dpdk-bf3-w10 [fast8]=moq-dev-moq-dpdk-bf3-fast)
for t in "$@"; do IFS=: read v s n <<< "$t"; O=$A/e2e-alloc-2026-12-22-bf3-${TAG}-$v-s$s-$n-notrace
timeout 300 nix develop --command just bench --relay ${P[$v]} --hosts $U/hosts-nobuild.toml --no-trace --monitor-peers --subscribers $s --warmup-seconds 15 --output $O > $O.log 2>&1; r=$?
echo "== $(basename $O) exit $r $(date +%T)"; [ $r = 0 ] || { tail -8 $O.log; exit 1; }
done; echo all done
