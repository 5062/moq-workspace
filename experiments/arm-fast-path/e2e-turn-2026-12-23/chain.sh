#!/usr/bin/env bash
# Checks and the card's relay build side by side, then three rounds. Usage: chain.sh <worktree> <scratch>
W=$1; S=$2; U=$(dirname $0); C=$(git -C $W rev-parse HEAD)
ssh -o BatchMode=yes USER@winterfell02ilom "cd moq-workspace && git checkout -q --detach $C && git submodule update --init --recursive -- deps/quinn >/dev/null 2>&1; git -C deps/quinn log -1 --format=%h; NIX_CONFIG='extra-experimental-features = nix-command flakes' timeout 1200 nix develop --command just build-moq-dev-moq-dpdk 2>&1 | tail -1" > $S/cardbuild.log 2>&1 & b=$!
bash $S/check-all.sh $S $W; cat $S/chk/result; date +%T; wait $b; cat $S/cardbuild.log
grep -q 'finished' $S/chk/result && ! grep -E 'exit [1-9]' $S/chk/result || { echo checks failed; exit 1; }
L=(); for n in 1 2 3; do for s in 1600 800 400 200 100; do L+=(fast8:$s:flat:$n); done; L+=(w12:1600:flat:$n); for s in 1600 400 100; do L+=(fast8:$s:kf:$n); done; L+=(w12:1600:kf:$n); done; L[0]+=:build
bash $U/run.sh $W "${L[@]}"
