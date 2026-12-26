#!/usr/bin/env bash
# diag.sh NAME PROFILE "EVEN ODD" FLOW_LIMIT [CONTROL_LINE]: one shaped run at 1,600 subscribers, sampled for 20 s.
set -u
S=$(dirname "$0"); A=/home/USER/moq-workspace/artifacts
on() { timeout 100 ssh -o BatchMode=yes USER@winterfell01 "cd /var/tmp/shape-links-USER && $1"; }
on "ip -br link show shape-even >/dev/null" || { echo "$1: the shaper is down"; exit 1; }
on "printf '%s\n' '$3' 'flow $4' ${5:+'$5'} '' >> control; sleep 2; tail -2 log" > $S/$1.before
"$S/gate.sh" "$1" "$2" ${SUBS:-1600} 20480 --duration-seconds ${SECS:-20} > $S/$1.run 2>&1 &
for _ in $(seq 90); do grep -q "workload running" $A/links-gate-$1.log 2>/dev/null && break; sleep 1; done
sleep 9; timeout 100 ssh -o BatchMode=yes USER@winterfell02ilom "cd /var/tmp/shape-links-USER && python3 sample_sf.py ${SECS:-20} $1.p0 && cat $1.p0" > $S/$1.p0 &
on "taskset -c 60 python3 sample.py ${SECS:-20} $1.bin"; wait
on "echo >> control; sleep 1; tail -2 log" > $S/$1.after
scp -q USER@winterfell01:/var/tmp/shape-links-USER/$1.bin $S/
echo "=== $1: $2, links '$3', flow limit $4 ${5:-}"; grep -v "  all " $S/$1.run
paste $S/$1.before $S/$1.after | sed -E 's/.*(shape-[a-z]+): Sent [0-9]+ bytes ([0-9]+) pkt \(dropped ([0-9]+),.*Sent [0-9]+ bytes ([0-9]+) pkt \(dropped ([0-9]+),.*/\1 \2 \3 \4 \5/' | awk '{printf "  %s: link sent %d, dropped %d\n", $1, $4-$2, $5-$3}'
sed 's/\x1b\[[0-9;]*m//g' $(find $A/links-gate-$1 -name relay.log) | grep "DPDK drops" | tail -1 | sed 's/.*tx_no/  relay card: tx_no/'
python3 $S/drops.py $S/$1.bin
python3 $S/hot.py $S/$1.bin
python3 $S/uplink.py $S/$1.p0
