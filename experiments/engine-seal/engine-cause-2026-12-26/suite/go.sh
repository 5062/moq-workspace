#!/bin/bash
# go.sh OUT PROFILE SUBS: one bench with the sampler in its steady part
S=$(dirname "$0"); H=USER@winterfell02ilom
$S/run.sh engine-cause-2026-12-26/$1 $2 $3 > $S/last-$1.log 2>&1 & p=$!
[ -n "$CANARY" ] && { ssh $H "python3 -c 'import os,time;exec(open(0).read())' && engine-proto/canary 12 5" < $S/wait.py > $S/c-$1.txt 2>&1 & c=$!; }
ssh $H 'python3 - 12 '$(( $3 * 30 )) < <(echo 'import time;exec(open("/dev/null").read())'; sed '1i import os,time' $S/wait.py; cat $S/sample.py) > $S/s-$1.txt 2>&1
wait $p $c; echo "$1 $(tail -1 $S/last-$1.log | cut -c1-80)"; cat $S/s-$1.txt
[ -n "$CANARY" ] && cat $S/c-$1.txt
