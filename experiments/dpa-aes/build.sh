#!/usr/bin/env bash
# Build on the BlueField-3 Arm side (DOCA installed): ./build.sh && build/aes_bench mlx5_0
set -euo pipefail
cd "$(dirname "$0")"
doca=/opt/mellanox/doca
mkdir -p build
"$doca/tools/dpacc" aes_dev.c -o build/aes_dev.a -mcpu=nv-dpa-bf3 -hostcc=gcc \
	-hostcc-options="-O2 -Wall -Wextra -Wno-deprecated-declarations -DFLEXIO_ALLOW_EXPERIMENTAL_API" \
	--devicecc-options="-O2 -Wall -Wextra -Wno-deprecated-declarations -DFLEXIO_DEV_ALLOW_EXPERIMENTAL_API -I$PWD" \
	--app-name=aes_app -device-libs="-L$doca/lib/aarch64-linux-gnu -ldoca_dpa_dev" -I"$doca/include"
gcc -O2 -Wall -Wextra -march=armv8.2-a+crypto -DDOCA_ALLOW_EXPERIMENTAL_API aes_host.c build/aes_dev.a \
	$(pkg-config --cflags --libs doca-dpa doca-common libflexio) -libverbs -lmlx5 -o build/aes_bench
# Crypto work requests from DPA-owned queue pairs (FlexIO, not DOCA DPA):
# build/mmo_probe mlx5_0 (does the engine accept one), build/mmo_bench mlx5_0 (how fast)
flexio=/opt/mellanox/flexio
"$doca/tools/dpacc" mmo_dev.c -o build/mmo_dev.a -mcpu=nv-dpa-bf3 -hostcc=gcc \
	-hostcc-options="-O2 -Wall -Wextra -DFLEXIO_ALLOW_EXPERIMENTAL_API -I$flexio/include" \
	--devicecc-options="-O2 -Wall -Wextra -DFLEXIO_DEV_ALLOW_EXPERIMENTAL_API -I$flexio/include -I$PWD" \
	--app-name=mmo_app
for p in mmo_probe mmo_bench; do
	gcc -O2 -Wall -Wextra -march=armv8.2-a+crypto $p.c build/mmo_dev.a $(pkg-config --cflags --libs libflexio) \
		-libverbs -lmlx5 -lcrypto -lpthread -o build/$p
done
# The same fan-out packet built and sent by Arm cores alone, to compare with mmo_bench gather ... send.
gcc -O2 -Wall -Wextra arm_fanout.c -libverbs -lmlx5 -lcrypto -lpthread -o build/arm_fanout
# GCM engine fan-out test, against the DOCA DPDK: run gcm_fanout as gcm-sweep.sh runs crypto-perf.
PKG_CONFIG_PATH=/opt/mellanox/dpdk/lib/aarch64-linux-gnu/pkgconfig \
	sh -c 'gcc -O2 -Wall -Wextra gcm_fanout.c $(pkg-config --cflags --libs libdpdk) -lcrypto -o build/gcm_fanout'
