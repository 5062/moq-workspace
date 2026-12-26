#!/bin/bash
# run.sh OUT RELAY SUBSCRIBERS [extra bench arguments]
cd /home/USER/moq-workspace
S=$(dirname "$0"); out=$1 relay=$2 subs=$3; shift 3
ssh -n USER@winterfell02ilom 'pgrep -a "moq-relay|mmo_bench|quic-open"' && { echo busy; exit 1; }
python $S/bench.py bench --suite $S/moq-trace.toml --hosts $S/hosts.toml --relay $relay --no-trace --monitor-peers --subscribers $subs --warmup-seconds 15 --output artifacts/$out "$@" 2>&1
