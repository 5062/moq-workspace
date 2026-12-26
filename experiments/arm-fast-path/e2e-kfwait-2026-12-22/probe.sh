#!/usr/bin/env bash
# After the thread runs: build the probe on the card, then run it. The kfp8 and kfp12 profiles use the probe binary with 8 and 12 pool threads.
W=$1; O=$2; U=/home/USER/moq-workspace/artifacts/e2e-kfwait-2026-12-22-setup
for i in $(seq 120); do grep -q 'exited with' $O && break; sleep 5; done; grep -q 'all done' $O || { echo "thread runs did not finish"; exit 1; }
ssh -o BatchMode=yes USER@winterfell02ilom 'timeout 900 bash -s' < $U/build.sh || exit 1
for v in 8 12; do mv /tmp/claude-1000/kfp$v.toml $U/moq-dev-moq-dpdk-bf3-kfp$v.toml; done
bash $U/run.sh $W kfp8:1600:kf:1 kfp12:1600:kf:1 kfp8:400:kf:1 kfp8:1600:kf:2
