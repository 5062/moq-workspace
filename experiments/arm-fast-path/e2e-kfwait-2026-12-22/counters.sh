#!/usr/bin/env bash
# Read-only: the subscriber host's receive counters once a second for $1 seconds, as "epoch received out_of_buffer socket_overflow".
timeout $(($1+20)) ssh -o BatchMode=yes USER@winterfell01 "for i in \$(seq $1); do echo \$(date +%s.%N) \$(ethtool -S ens2f0np0 2>/dev/null | awk '/ rx_packets:/{r=\$2} / rx_out_of_buffer:/{o=\$2} END{print r,o}') \$(awk '/^Udp: [0-9]/{print \$6}' /proc/net/snmp); sleep 1; done"
