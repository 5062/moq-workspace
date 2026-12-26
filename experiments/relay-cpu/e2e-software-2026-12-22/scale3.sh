#!/usr/bin/env bash
# Every size on both relays with all three savings, order alternating by round, then 8 workers at 1,600.
W=$1; R=/home/USER/moq-workspace/artifacts/e2e-software-2026-12-22-setup/run.sh
for n in 1 2 3; do t=(); for s in 100 200 400 800 1600; do [ $((n%2)) = 1 ] && t+=(w15-step3:$s:$n fast8-step3:$s:$n) || t+=(fast8-step3:$s:$n w15-step3:$s:$n); done
bash $R $W stage4b 15 "${t[@]}" || exit 1; done
bash $R $W stage4b 15 w8-step3:1600:1 w8-step3:1600:2
