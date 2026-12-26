#!/usr/bin/env bash
# Usage: run.sh <worktree> <shared|free|recv06|all06|own6>:<subscribers>:<flat|kf>:<round>... ; untraced runs, 15 s warm-up, with thread placement samples from the card.
cd "$1"; shift; source /home/USER/moq-workspace/.envrc.local; export MOQ_TRACE_SUDO_PASSWORD
A=/home/USER/moq-workspace/artifacts; U=$A/e2e-tune-2026-12-23-setup
cp $U/moq-dev-moq-dpdk-bf3-*.toml profiles/; trap 'for p in $U/moq-dev-moq-dpdk-bf3-*.toml; do rm -f profiles/$(basename $p); done' EXIT
for t in "$@"; do IFS=: read v s k n <<< "$t"; O=$A/e2e-tune-2026-12-23-bf3-$v-$k-s$s-$n-notrace
[ $k = kf ] && z="--object-size 12603 --keyframe-size 126030" || z=
a=; [ $v = all06 ] && a='--relay-cpu 0-6'; [ $v = own6 ] && a='--relay-cpu 0-5'
case $v in recv06) c=0-6;; own6) c=6;; *) c=-;; esac
timeout 90 ssh -o BatchMode=yes USER@winterfell02ilom "bash -s -- $c" < $U/place.sh > $O.place 2>&1 & q=$!
timeout 300 nix develop --command moq-trace bench --relay moq-dev-moq-dpdk-bf3-$v --hosts $U/hosts-nobuild.toml --no-trace --monitor-peers --subscribers $s $z $a --warmup-seconds 15 --output $O > $O.log 2>&1; r=$?
echo "== $(basename $O) exit $r $(date +%T)"; [ $r = 0 ] || { tail -8 $O.log; exit 1; }
wait $q; mv $O.place $O/place.txt
done; echo all done
