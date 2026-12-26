#!/usr/bin/env bash
# The rest of the per-step runs, then every size on both improved relays, order alternating by round.
W=$1; R=/home/USER/moq-workspace/artifacts/e2e-software-2026-12-22-setup/run.sh
bash $R $W software 15 w8-quiet:400:1 fast8-{step0,step2}:400:1 w8-{quiet,notrace,step2,step1,step0}:400:2 fast8-{step2,step0}:400:2 || exit 1
for n in 1 2 3; do t=(); for s in 100 200 400 800 1600; do [ $((n%2)) = 1 ] && t+=(w15-step2:$s:$n fast8-step2:$s:$n) || t+=(fast8-step2:$s:$n w15-step2:$s:$n); done
bash $R $W stage4b 15 "${t[@]}" || exit 1; done
bash $R $W stage4b 15 w8-step2:1600:1 w8-step2:1600:2
