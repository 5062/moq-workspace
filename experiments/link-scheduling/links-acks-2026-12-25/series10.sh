#!/usr/bin/env bash
# Do acknowledgements cause the delay that comes with load? Mostly with links that queue
# 2,000 packets, so whole-keyframe bursts drop nothing; then the usual queue, and the ordinary relay.
set -u
S=$(dirname "$0"); H=USER@winterfell01; D=/var/tmp/shape-links-USER
for _ in $(seq 2000); do timeout 20 ssh -o BatchMode=yes $H "grep -q '^links up' $D/log" 2>/dev/null && break; sleep 10; done
timeout 20 ssh -o BatchMode=yes $H "grep -q '^links up' $D/log" || { echo "shaper never started"; exit 1; }
timeout 20 ssh -o BatchMode=yes $H "nohup sh -c 'sleep 4500; pkill -u USER -f \"^tail -n0 -f control\"' > /dev/null 2>&1 < /dev/null &"
export SECS=60; M="10 100"
$S/diag.sh ack-usual-1 gate-ack-usual "$M" 2000
$S/diag.sh ack-10-1 gate-ack-10 "$M" 2000
$S/diag.sh ack-40-1 gate-ack-40 "$M" 2000
$S/diag.sh ack-40-2 gate-ack-40 "$M" 2000
$S/diag.sh ack-10-2 gate-ack-10 "$M" 2000
$S/diag.sh ack-usual-2 gate-ack-usual "$M" 2000
$S/diag.sh ack-ord-usual gate-ack-ord "$M" 2000
$S/diag.sh ack-ord-10 gate-ack-ord-10 "$M" 2000
$S/diag.sh ack-q100-usual gate-ack-usual "$M" 100
$S/diag.sh ack-q100-10 gate-ack-10 "$M" 100
echo done
