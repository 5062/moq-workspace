#!/usr/bin/env bash
# gate.sh NAME PROFILE SUBSCRIBERS PORT [extra bench args]: one run of the gate, with the
# receiver's NIC drop counter around it. Port 20480 is shaped, 24576 is not.
set -u
cd /home/USER/moq-workspace/.claude/worktrees/fanout-scheduling
source /home/USER/moq-workspace/.envrc.local  # the runner's own sudo setting for the hosts
name=$1 profile=$2 subs=$3 port=$4; shift 4
out=/home/USER/moq-workspace/artifacts/links-gate-$name
[ -e "$out" ] && { echo "$name exists"; exit 1; }
nic() { ssh -o BatchMode=yes USER@winterfell01 "ethtool -S ens2f0np0 | awk '/rx_out_of_buffer:/{print \$2}'"; }
before=$(nic)
nix develop --command moq-trace bench --relay "$profile" --hosts /home/USER/moq-workspace/experiments/hosts-bf3-e2e.toml \
  --subscribers "$subs" --object-size 12603 --keyframe-size 126030 --uplink-mbps 25 --subscriber-port "$port" \
  --no-trace --warmup-seconds 10 --duration-seconds 20 --output "$out" "$@" > "$out.log" 2>&1
echo "$name: exit $?, NIC receive drops $(($(nic) - before))"
grep -iE "^[a-z0-9-]+: error|^error" "$out.log" | cut -c1-300
python3 - "$out" <<'P'
import json, pathlib, sys
for f in pathlib.Path(sys.argv[1]).rglob("monitoring-summary.json"):
    d = json.load(open(f))
    for r in d["latency"]:
        if r["objects"] != "all": print(f"  {r['connections']:5}{r['objects']:9}{r['frames']:8} p50 {r['p50_ns']/1e6:6.1f}  p99 {r['p99_ns']/1e6:6.1f} ms")
    c = next((r["mean_cpu_cores"] for r in d["resources"] if r["role"] == "relay"), None)
    print(f"  relay {c:.2f} cores, {d['total_objects_per_second']:.0f} objects/s")
P
