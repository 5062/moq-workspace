#!/usr/bin/env bash
# Usage: tail.sh <worktree> <subscribers> <label>:<profile>:<build|nobuild>... ; header captures during the settled part of each run.
cd "$1"; N=$2; shift 2; source /home/USER/moq-workspace/.envrc.local; export MOQ_TRACE_SUDO_PASSWORD
A=/home/USER/moq-workspace/artifacts; U=$A/e2e-tail-2026-12-22-setup; h=USER@winterfell01
cp $U/moq-dev-moq-dpdk-bf3-w10.toml profiles/; trap 'rm -f profiles/moq-dev-moq-dpdk-bf3-w10.toml' EXIT
scp -q $U/snap.sh $h:/var/tmp/relay-tail-snap.sh
for v in "$@"; do IFS=: read l p b <<< "$v"; O=$A/e2e-tail-2026-12-22-bf3-$l-s$N-notrace; R=/var/tmp/relay-tail-$l-s$N.pcap
[ $b = build ] && H=/home/USER/moq-workspace/experiments/hosts-bf3-colocated.toml || H=$U/hosts-nobuild.toml
printf '%s\n' "$MOQ_TRACE_SUDO_PASSWORD" | ssh -o BatchMode=yes $h 'read -r pw; for i in $(seq 9000); do pgrep -x moq-bench >/dev/null && break; sleep 0.1; done; pgrep -x moq-bench >/dev/null || { echo "no bench seen"; exit 1; }; sleep 17; bash /var/tmp/relay-tail-snap.sh start; printf "%s\n" "$pw" | sudo -S -p "" timeout -s INT 15 tcpdump -Z USER -i ens2f0np0 -s 64 -B 524288 -w '$R' udp port 4443; bash /var/tmp/relay-tail-snap.sh end; ls -l '$R > $O.host.txt 2>&1 &
cap=$!
timeout 900 nix develop --command just bench --relay $p --hosts $H --subscribers $N --warmup-seconds 15 --no-trace --monitor-peers --output $O > $O.log 2>&1; r=$?; echo "== $l bench exit $r $(date +%T)"
[ $r = 0 ] || { tail -5 $O.log; kill $cap; exit $r; }
wait $cap; grep "dropped\|captured\|pcap$" $O.host.txt; mv $O.host.txt $O/host.txt
( scp -q -C $h:$R $O/wire.pcap && [ "$(sha256sum < $O/wire.pcap)" = "$(ssh -o BatchMode=yes $h sha256sum "<" $R)" ] && ssh -o BatchMode=yes $h "rm -f $R" && echo "$l copied, removed from host" || echo "$l COPY FAILED, still on host" )
done; ssh -o BatchMode=yes $h 'rm -f /var/tmp/relay-tail-snap.sh; ls /var/tmp/relay-* 2>/dev/null || echo "no captures left on host"'; echo all done
