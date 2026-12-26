#!/usr/bin/env bash
# The rest of the runs: finish the 1024 ring, then the same at 8192, then put 1024 back whatever happens.
W=$1; U=$(dirname "$0")
bash $U/cap.sh $W 1024 fast8:1600:cap:2 fast12:1600:cap:1 || exit 1
trap 'bash $U/ring.sh 1024' EXIT
bash $U/ring.sh 8192
bash $U/cap.sh $W 8192 fast8:1600:cap:1 fast12:1600:cap:1 fast8:1600:cap:2 fast8:1600:nocap:1 fast12:1600:nocap:1 fast12:1600:nocap:2 fast8:1600:nocap:2 w10:1600:nocap:1 w10:1600:nocap:2
