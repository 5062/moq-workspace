#!/usr/bin/env bash
# run.sh: stage 2's 72 runs, in a shuffled order. Skips the runs that are done, so it can be
# started again. Needs experiments/shape-links.sh running on winterfell01 with its input
# following $D/control.
set -u
A=/home/USER/moq-workspace/artifacts; R=$A/room-2026-12-25-setup; D=/var/tmp/shape-links-USER
W=/home/USER/moq-workspace/.claude/worktrees/fanout-scheduling
on() { timeout "$1" ssh -o BatchMode=yes -o ServerAliveInterval=15 USER@winterfell01 "cd $D && $2" < /dev/null; }
cd "$W" && source /home/USER/moq-workspace/.envrc.local  # the runner's own sudo setting for the hosts
rates_now=
one() { # NAME PROFILE SUBS "EVEN ODD"
  local out=$A/room-2026-12-25-$1 up=
  [ -e "$out.ok" ] && return 0
  if [ -e "$out" ]; then mv "$out" "$out-failed-$(date +%s)"; fi
  # Wait for the shaper, up to an hour if it went away
  for _ in $(seq 240); do on 20 'ip -br link show shape-even > /dev/null 2>&1 && ip -br link show shape-odd > /dev/null 2>&1 && grep -q "^links up" log' && { up=1; break; }; rates_now=; sleep 15; done
  [ -n "$up" ] || { echo "the shaper is down"; exit 1; }
  if [ "$rates_now" != "$4" ]; then
    on 20 "echo '$4' >> control; sleep 2; tail -1 log" | grep -q "even ports ${4% *} Mbit/s, odd ports ${4#* } Mbit/s" || { echo "$1: rates not set"; return 1; }
    rates_now=$4
  fi
  nix develop --command moq-trace bench --relay "$2" --hosts /home/USER/moq-workspace/experiments/hosts-bf3-e2e.toml \
    --subscribers "$3" --object-size 12603 --keyframe-size 126030 --uplink-mbps 25 --subscriber-port 20480 \
    --no-trace --warmup-seconds 10 --duration-seconds "${SECS:-120}" --output "$out" > "$out.log" 2>&1 &
  local pid=$!
  for _ in $(seq 90); do grep -q "workload running" "$out.log" 2>/dev/null && break; kill -0 $pid 2>/dev/null || break; sleep 1; done
  sleep 11; on 200 "python3 window.py $((${SECS:-120} - 5))" > "$out.window"
  wait $pid; local rc=$?
  on 20 'ip -br link show shape-even > /dev/null 2>&1' || { echo "$1: the shaper went away"; return 1; }
  if [ $rc = 0 ] && [ -s "$out.window" ] && ls "$out"/*/monitoring-summary.json > /dev/null 2>&1; then
    echo "$2 $3 $4" > "$out.ok"; echo "$(date +%T) $1 ok"
  else echo "$(date +%T) $1 failed, exit $rc"; return 1; fi
}
mapfile -t todo < <(python3 -c '
import random
r = random.Random(20261225)
for rep in (1, 2, 3):
    cells = [(s, l) for s in (400, 1600) for l in ("10 10", "25 25", "100 100", "10 100")]; r.shuffle(cells)
    for s, l in cells:
        relays = ["ordinary-w8", "ordinary-w12", "pool"]; r.shuffle(relays)
        for p in relays: print(f"{p}-s{s}-l{l.replace(chr(32), chr(43))}-{rep}|gate-{p}|{s}|{l}")')
[ $# = 0 ] || todo=("${todo[@]:0:$1}")
fails=0
for pass in 1 2; do for t in "${todo[@]}"; do
  IFS='|' read -r n p s l <<< "$t"; one "$n" "$p" "$s" "$l" || fails=$((fails + 1))
  [ $fails -lt 8 ] || { echo "too many failures"; exit 1; }
done; done
echo "done: $(ls $A/room-2026-12-25-*.ok | wc -l) of ${#todo[@]}"
