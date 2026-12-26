# On the card: move the receive thread to CPUs $1 ("-" leaves it), then sample every relay thread's CPU, run time and run-queue wait over the measured seconds.
for i in $(seq 300); do p=$(pgrep -x 'moq-relay|moq-relay-share|moq-relay-gathe|moq-relay-bound' | head -1); [ -n "$p" ] && break; sleep 0.1; done; sleep 3
[ "$1" = - ] || for t in /proc/$p/task/*; do [ "$(cat $t/comm)" = quinn-receive ] && taskset -pc $1 ${t##*/}; done
snap(){ echo "@@ $1 $(awk '{print $1}' /proc/uptime)"; for t in /proc/$p/task/*; do echo "T ${t##*/} $(tr ' ' _ < $t/comm) $(cat $t/schedstat) $(grep Cpus_allowed_list $t/status | cut -f2)"; done; }
sleep 14; snap start; for i in $(seq 60); do ps -L -p $p -o psr=,stat=,comm= | awk '$2~/R/{print "R",$1,$3}'; echo .; sleep 0.2; done; snap end
