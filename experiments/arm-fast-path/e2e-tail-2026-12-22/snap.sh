# Read-only counters of the subscriber host: CPU time, softirq backlog, and each bench thread's run-queue wait.
echo "@@ $1 $(awk '{print $1}' /proc/uptime)"; grep '^cpu' /proc/stat; echo "@softnet"; cat /proc/net/softnet_stat; echo "@udp"; grep '^Udp:' /proc/net/snmp
for p in $(pgrep -x moq-bench); do r=$(tr '\0' ' ' < /proc/$p/cmdline | grep -o 'subscribe\|publish' | head -1); for t in /proc/$p/task/*; do echo "thread $r $p ${t##*/} $(tr ' ' _ < $t/comm) $(cat $t/schedstat)"; done; done
