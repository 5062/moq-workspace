#!/usr/bin/env bash
# AES-128-GCM seal: mlx5 engine vs OpenSSL on the BF3 Arm cores, via dpdk-test-crypto-perf.
# Open (decrypt) is in gcm-open.sh.
set -u
C="+net_raw,+net_admin,+ipc_lock,+sys_rawio"
P="$HOME/moq-caps/setpriv --inh-caps $C --ambient-caps $C --"
B=/nix/store/c40rk1fxqd0ba5vffaznp1vk501417yl-dpdk-26.03/bin/dpdk-test-crypto-perf
AEAD="--optype aead --aead-algo aes-gcm --aead-op encrypt --aead-key-sz 16 --aead-iv-sz 12 --aead-aad-sz 16 --digest-sz 16"
ENGINE="-a 0000:03:00.0,class=crypto,algo=1"
SW="--vdev crypto_openssl --no-pci"
perf() { # name lcores eal devtype test args...
  local name=$1 lcores=$2 eal=$3 dev=$4; shift 4
  echo "## $name lcores=$lcores $*"
  timeout 120 $P $B -l "$lcores" --in-memory $eal -- --devtype "$dev" $AEAD --silent "$@" 2>&1 \
    | grep -E "^ *(lcore|[0-9])|^#[ ]*(lcore|[0-9]|cycles|time)|Error|error|Failed" | grep -v "^#.*:" | head -40
}
for bs in 1 8 32; do
  perf engine 10,11 "$ENGINE" mlx5_pci --ptest throughput --buffer-sz 64,256,1200,1400,16384 --burst-sz $bs --total-ops 2000000
done
for lc in 10-12 10-14; do
  perf engine $lc "$ENGINE" mlx5_pci --ptest throughput --buffer-sz 1200 --burst-sz 32 --total-ops 4000000
done
perf engine-latency 10,11 "$ENGINE" mlx5_pci --ptest latency --buffer-sz 64,1200,16384 --burst-sz 1 --total-ops 200000
perf engine-latency 10,11 "$ENGINE" mlx5_pci --ptest latency --buffer-sz 1200 --burst-sz 32 --total-ops 200000
for bs in 1 32; do
  perf openssl 10,11 "$SW" crypto_openssl --ptest throughput --buffer-sz 64,256,1200,1400,16384 --burst-sz $bs --total-ops 2000000
done
perf openssl-latency 10,11 "$SW" crypto_openssl --ptest latency --buffer-sz 64,1200,16384 --burst-sz 1 --total-ops 200000
