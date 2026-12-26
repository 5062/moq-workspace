#!/usr/bin/env bash
# Wait for a loaded moq-relay, let warm-up pass, then perf-record it for 15 s. Sudo password on stdin.
set -u
read -r PW
out=/var/tmp/moq-perf-fast; mkdir -p "$out"; cd "$out" || exit 1
ticks() { awk '{print $14+$15}' "/proc/$1/stat" 2>/dev/null || echo 0; }
busy=0
for _ in $(seq 600); do
  pid=$(pgrep -x moq-relay | head -1)
  if [ -z "$pid" ]; then busy=0; sleep 1; continue; fi
  a=$(ticks "$pid"); sleep 1; b=$(ticks "$pid"); d=$((b - a))
  if [ "$d" -ge 60 ]; then busy=$((busy + 1)); else busy=0; fi
  [ "$busy" -ge 5 ] && break
done
[ "$busy" -ge 5 ] || { echo "relay never reached load"; exit 1; }
echo "pid $pid loaded at $(date -u +%T), $d ticks/s"; sleep 12
ps -L -o tid,psr,pcpu,comm -p "$pid" | sort -k3 -nr | head -22
echo "$PW" | sudo -S -p '' perf record -F 999 --call-graph dwarf,8192 -p "$pid" -o "$out/perf.data" -- sleep 15 2>"$out/perf.err"
echo "$PW" | sudo -S -p '' chown "$USER" "$out/perf.data"
echo "recorded until $(date -u +%T)"; ls -la "$out/perf.data"; tail -3 "$out/perf.err"
