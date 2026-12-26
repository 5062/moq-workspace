#!/usr/bin/env bash
# What the delay on mixed links comes from: link queue (100 or 2,000 packets) crossed with
# where the relay receives (its workers or a thread), the slow half taken away, and few subscribers.
set -u
S=$(dirname "$0"); H=USER@winterfell01; D=/var/tmp/shape-links-USER
for _ in $(seq 2000); do timeout 20 ssh -o BatchMode=yes $H "grep -q '^links up' $D/log" 2>/dev/null && break; sleep 10; done
timeout 20 ssh -o BatchMode=yes $H "grep -q '^links up' $D/log" || { echo "shaper never started"; exit 1; }
timeout 20 ssh -o BatchMode=yes $H "nohup sh -c 'sleep 5400; pkill -u USER -f \"^tail -n0 -f control\"' > /dev/null 2>&1 < /dev/null &"
export SECS=60; r() { "$S/diag.sh" "$@"; }
r why-base-1 gate-pool "10 100" 100
r why-longq-1 gate-pool "10 100" 2000
r why-thread-1 gate-pool-thread "10 100" 100
r why-both-1 gate-pool-thread "10 100" 2000
r why-allfast-1 gate-pool "100 100" 100
r why-loss-1 gate-pool-loss "10 100" 100
SUBS=100 r why-few-1 gate-pool "10 100" 100
r why-free-1 gate-pool "0 0" 100
echo half
r why-both-2 gate-pool-thread "10 100" 2000
r why-thread-2 gate-pool-thread "10 100" 100
r why-loss-2 gate-pool-loss "10 100" 100
r why-longq-2 gate-pool "10 100" 2000
r why-base-2 gate-pool "10 100" 100
echo done
