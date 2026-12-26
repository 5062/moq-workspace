#!/usr/bin/env bash
# Every size on both relays with the fixed subscriber, three rounds, order alternating.
for n in 1 2 3; do t=(); for s in 100 200 400 800 1600; do b=w8; [ $s = 1600 ] && b=w10
[ $((n%2)) = 1 ] && t+=($b:$s:$n fast8:$s:$n) || t+=(fast8:$s:$n $b:$s:$n); done
bash /home/USER/moq-workspace/artifacts/e2e-shard-2026-12-22-setup/scale.sh $1 "${t[@]}" || exit 1; done
