#!/usr/bin/env bash
# AES-128-GCM open (decrypt + tag check) vs seal: mlx5 engine vs OpenSSL on the BF3 Arm cores.
# crypto-perf only decrypts out-of-place with a test-vector file (gcm_vectors.py writes them), so
# seal runs out-of-place here too for a like-for-like comparison. Upstream DPDK 26.03: the DOCA
# build's crypto-perf times out on decrypt ("Unsupported case", errno 95). Out-of-place decrypt
# is slow on the engine; gcm_fanout layout 4 measures the in-place open the relay would use.
set -u
cd "$(dirname "$0")"
python3 gcm_vectors.py 64 1200 16384
C="+net_raw,+net_admin,+ipc_lock,+sys_rawio"
P="$HOME/moq-caps/setpriv --inh-caps $C --ambient-caps $C --"
B=/nix/store/c40rk1fxqd0ba5vffaznp1vk501417yl-dpdk-26.03/bin/dpdk-test-crypto-perf
AEAD="--optype aead --aead-algo aes-gcm --aead-key-sz 16 --aead-iv-sz 12 --aead-aad-sz 16 --digest-sz 16 --out-of-place --segment-sz 17000"
ENGINE="-a 0000:03:00.0,class=crypto,algo=1"
SW="--vdev crypto_openssl --no-pci"
perf() { # name lcores eal devtype op size args...
  local name=$1 lcores=$2 eal=$3 dev=$4 op=$5 sz=$6; shift 6
  echo "## $name $op lcores=$lcores size=$sz $*"
  timeout 60 $P $B -l "$lcores" --in-memory $eal -- --devtype "$dev" $AEAD --aead-op $op \
    --test-file gcm_$sz.data --test-name gcm --buffer-sz $sz --silent "$@" 2>&1 \
    | grep -E "^ +[0-9]|^#[ ]*(cycles|time)|rror|Failed|timed out" | head -20
}
for op in encrypt decrypt; do
  for sz in 64 1200 16384; do
    for bs in 1 32; do
      perf engine 10,11 "$ENGINE" mlx5_pci $op $sz --ptest throughput --burst-sz $bs --total-ops 2000000
      perf openssl 10,11 "$SW" crypto_openssl $op $sz --ptest throughput --burst-sz $bs --total-ops 2000000
    done
  done
  perf engine 10-12 "$ENGINE" mlx5_pci $op 1200 --ptest throughput --burst-sz 32 --total-ops 4000000
  perf engine-latency 10,11 "$ENGINE" mlx5_pci $op 1200 --ptest latency --burst-sz 1 --total-ops 200000
  perf openssl-latency 10,11 "$SW" crypto_openssl $op 1200 --ptest latency --burst-sz 1 --total-ops 200000
  perf engine-verify 10,11 "$ENGINE" mlx5_pci $op 1200 --ptest verify --burst-sz 32 --total-ops 100000
done
