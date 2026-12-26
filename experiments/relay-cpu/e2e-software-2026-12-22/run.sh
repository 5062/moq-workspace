#!/usr/bin/env bash
# Usage: run.sh <worktree> <label> <warm-up> <variant>:<subscribers>:<round>... ; one run each. Stops at the first failure.
cd "$1"; L=$2; w=$3; shift 3; source /home/USER/moq-workspace/.envrc.local; export MOQ_TRACE_SUDO_PASSWORD
A=/home/USER/moq-workspace/artifacts; U=$A/e2e-software-2026-12-22-setup
cp $U/moq-dev-moq-dpdk-sw-*.toml profiles/; trap 'rm -f profiles/moq-dev-moq-dpdk-sw-*.toml' EXIT
for t in "$@"; do IFS=: read v s n <<< "$t"; O=$A/e2e-$L-2026-12-22-bf3-$v-s$s-$n-notrace
timeout 240 nix develop --command just bench --relay moq-dev-moq-dpdk-sw-$v --hosts $U/hosts-nobuild.toml --no-trace --monitor-peers --subscribers $s --warmup-seconds $w --output $O > $O.log 2>&1; r=$?
echo "== $(basename $O) exit $r $(date +%T)"; [ $r = 0 ] || { tail -8 $O.log; exit 1; }
done; echo all done
