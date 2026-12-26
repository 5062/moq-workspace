#!/usr/bin/env bash
# Three interleaved rounds: both relays with 8 workers at every size, and the ordinary relay with 12 at 1,600. Usage: rounds.sh <worktree>
L=()
for n in 1 2 3; do
  for s in 100 200 400 800 1600; do L+=(fast8:$s:flat:$n w8:$s:flat:$n); done; L+=(w12:1600:flat:$n)
  for s in 100 400 1600; do L+=(w8:$s:kf:$n fast8:$s:kf:$n); done; L+=(w12:1600:kf:$n)
done
bash $(dirname $0)/run2.sh $1 "${L[@]}"
