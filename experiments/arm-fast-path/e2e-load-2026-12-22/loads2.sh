#!/usr/bin/env bash
# The Stage 2 relay with the timing probe under each load, one round per suffix given.
cd "$1"; S=$2; shift 2; source /home/USER/moq-workspace/.envrc.local; export MOQ_TRACE_SUDO_PASSWORD
A=/home/USER/moq-workspace/artifacts; H=/home/USER/moq-workspace/experiments/hosts-bf3-colocated.toml
run() { v=$1; h=$2; export PROBE_TRACKS=$3; shift 3; O=$A/e2e-load-2026-12-22-bf3-$v-notrace
timeout 900 nix develop --command just bench --relay moq-dev-moq-dpdk-bf3-fast --hosts $h --no-trace --monitor-peers --output $O "$@" > $O.log 2>&1; r=$?; echo "== $v exit $r pool $(grep -c '^PROBE ' $O/*/relay.log) driver $(grep -c '^DRIVER ' $O/*/relay.log) $(grep -h '^PROBELOSS' $O/*/relay.log)"; [ $r = 0 ] || tail -4 $O.log; }
run t4-2 $H 4 --subscribers 200
run k128-2 $H 1 --subscribers 200 --object-size 131072
run t4-3 $H 4 --subscribers 200
echo all done
