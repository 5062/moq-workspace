#!/usr/bin/env bash
# Usage: cap.sh <worktree> <ring label> <fast8|fast12|w10>:<subscribers>:<cap|nocap>:<round>... ; keyframe runs with per-second drop counts, and a 15 s header capture if asked.
cd "$1"; G=$2; shift 2; source /home/USER/moq-workspace/.envrc.local; export MOQ_TRACE_SUDO_PASSWORD
A=/home/USER/moq-workspace/artifacts; U=$A/e2e-kfsub-2026-12-22-setup; h=USER@winterfell01
cp $U/moq-dev-moq-dpdk-bf3-*.toml profiles/; trap 'for p in $U/moq-dev-moq-dpdk-bf3-*.toml; do rm -f profiles/$(basename $p); done; ssh -o BatchMode=yes $h "rm -f /var/tmp/relay-kf-snap.sh"' EXIT
scp -q $U/snap.sh $h:/var/tmp/relay-kf-snap.sh
for t in "$@"; do IFS=: read v s c n <<< "$t"; O=$A/e2e-kfsub-2026-12-22-bf3-$v-r$G-$c-s$s-$n-notrace; R=/var/tmp/relay-kf-$v-r$G-s$s-$n.pcap
p=moq-dev-moq-dpdk-bf3-$v; [ $v = fast8 ] && p=moq-dev-moq-dpdk-bf3-fast
bash $U/counters.sh 55 > $O.counters & k=$!; cap=
[ $c = cap ] && { printf '%s\n' "$MOQ_TRACE_SUDO_PASSWORD" | timeout 120 ssh -o BatchMode=yes $h 'read -r pw; for i in $(seq 600); do pgrep -x moq-bench >/dev/null && break; sleep 0.1; done; pgrep -x moq-bench >/dev/null || { echo "no bench seen"; exit 1; }; sleep 17; bash /var/tmp/relay-kf-snap.sh start; printf "%s\n" "$pw" | sudo -S -p "" timeout -s INT 12 tcpdump -Z USER -i ens2f0np0 -s 64 -B 1048576 -w '$R' udp port 4443; bash /var/tmp/relay-kf-snap.sh end; ls -l '$R > $O.host.txt 2>&1 & cap=$!; }
timeout 300 nix develop --command just bench --relay $p --hosts $U/hosts-nobuild.toml --no-trace --monitor-peers --subscribers $s --object-size 12603 --keyframe-size 126030 --warmup-seconds 15 --output $O > $O.log 2>&1; r=$?
echo "== $(basename $O) exit $r $(date +%T)"; [ $r = 0 ] || { tail -8 $O.log; exit 1; }
wait $k; mv $O.counters $O/counters.txt; [ $c = cap ] || continue
wait $cap; grep "dropped\|captured\|pcap$" $O.host.txt; mv $O.host.txt $O/host.txt
scp -q -C $h:$R $O/wire.pcap && [ "$(sha256sum < $O/wire.pcap)" = "$(ssh -o BatchMode=yes $h sha256sum "<" $R)" ] && ssh -o BatchMode=yes $h "rm -f $R" && echo "copied, removed from host" || echo "COPY FAILED, still on host"
done; ssh -o BatchMode=yes $h 'ls /var/tmp/relay-*.pcap 2>/dev/null || echo "no captures left on host"'; echo all done
