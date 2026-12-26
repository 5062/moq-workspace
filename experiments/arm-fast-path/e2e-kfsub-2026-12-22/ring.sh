#!/usr/bin/env bash
# Usage: ring.sh <1024|8192> ; sets the subscriber host's receive ring on the test port and prints it. 1024 is what it had before these tests.
source /home/USER/moq-workspace/.envrc.local
printf '%s\n' "$MOQ_TRACE_SUDO_PASSWORD" | timeout 40 ssh -o BatchMode=yes USER@winterfell01 "sudo -S -p '' ethtool -G ens2f0np0 rx $1; sleep 3; ethtool -g ens2f0np0 | awk '/Current/{c=1} c&&/^RX:/{print \"ring\",\$2}'; ethtool ens2f0np0 | grep -i 'link det'; ip -br addr show ens2f0np0"
