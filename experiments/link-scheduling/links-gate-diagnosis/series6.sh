#!/usr/bin/env bash
set -u
S=$(dirname "$0"); H=USER@winterfell01; D=/var/tmp/shape-links-USER
for _ in $(seq 2000); do ssh -o BatchMode=yes $H "grep -q '^links up' $D/log" 2>/dev/null && break; sleep 10; done
ssh -o BatchMode=yes $H "grep -q '^links up' $D/log" || { echo "shaper never started"; exit 1; }
ssh -o BatchMode=yes $H "cd $D && nohup sh -c 'sleep 4500; pkill -u USER -f \"^tail -n0 -f control\"' > /dev/null 2>&1 &"
f=gate-moq-dev-moq-dpdk-bf3
$S/diag.sh d-mixed $f-fast "10 100" 100
$S/diag.sh d-ordinary $f "10 100" 100
$S/diag.sh d-longq $f-fast "10 100" 2000
$S/diag.sh d-thread $f-fast-thread "10 100" 100
$S/diag.sh d-free $f-fast "0 0" 100
echo done
