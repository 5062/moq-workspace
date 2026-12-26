#!/usr/bin/env bash
# Usage: run.sh <worktree> <variant>:<subscribers>:<kf|flat>:<round>... ; one untraced run each, 15 s warm-up. Stops at the first failure.
# kf: a 126,030-byte keyframe and 29 objects of 12,603 bytes, the byte rate of flat's 30 objects of 16,384.
cd "$1"; shift; source /home/USER/moq-workspace/.envrc.local; export MOQ_TRACE_SUDO_PASSWORD
A=/home/USER/moq-workspace/artifacts; U=$A/e2e-keyframe-2026-12-22-setup
for w in 10 12 15; do sed "s|TOKIO_WORKER_THREADS = \"10\"|TOKIO_WORKER_THREADS = \"$w\"|" $U/moq-dev-moq-dpdk-bf3-w10.toml > profiles/moq-dev-moq-dpdk-bf3-w$w.toml; done; trap 'rm -f profiles/moq-dev-moq-dpdk-bf3-w1[025].toml' EXIT
for t in "$@"; do IFS=: read v s k n <<< "$t"; O=$A/e2e-keyframe-2026-12-22-bf3-$v-$k-s$s-$n-notrace
case $v in w8) p=moq-dev-moq-dpdk-bf3;; fast8) p=moq-dev-moq-dpdk-bf3-fast;; *) p=moq-dev-moq-dpdk-bf3-$v;; esac
[ $k = kf ] && z="--object-size 12603 --keyframe-size 126030" || z=
timeout 300 nix develop --command just bench --relay $p --hosts $U/hosts-nobuild.toml --no-trace --monitor-peers --subscribers $s $z --warmup-seconds 15 --output $O > $O.log 2>&1; r=$?
echo "== $(basename $O) exit $r $(date +%T)"; [ $r = 0 ] || { tail -8 $O.log; exit 1; }
done; echo all done
