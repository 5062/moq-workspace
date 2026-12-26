#!/usr/bin/env bash
# Is what is left load? The long queue at 400 and 100 subscribers, and with every link fast.
S=$(dirname "$0"); export SECS=60
SUBS=100 $S/diag.sh why-few-longq gate-pool "10 100" 2000
SUBS=400 $S/diag.sh why-400-longq gate-pool "10 100" 2000
$S/diag.sh why-allfast-longq gate-pool "100 100" 2000
$S/diag.sh why-free-2 gate-pool "0 0" 100
echo done
