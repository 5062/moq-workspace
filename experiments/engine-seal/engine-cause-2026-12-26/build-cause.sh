#!/bin/bash
# build.sh NAME: build the working Quinn on the card as moq-relay-NAME
cd /home/USER/moq-workspace; H=USER@winterfell02ilom
rsync -rlc --delete --out-format=%n --exclude target --exclude .git /tmp/claude-1000/-home-USER-moq-workspace/e08943cb-14b9-410d-a1a9-c7949a3550e3/scratchpad/quinn-cause/ $H:engine-proto/deps/quinn/ | grep -v '/$' > /tmp/claude-1000/-home-USER-moq-workspace/e08943cb-14b9-410d-a1a9-c7949a3550e3/scratchpad/changed
cat /tmp/claude-1000/-home-USER-moq-workspace/e08943cb-14b9-410d-a1a9-c7949a3550e3/scratchpad/changed
ssh $H "cd ~/engine-proto/deps/quinn && xargs -r touch; export NIX_CONFIG='extra-experimental-features = nix-command flakes'; cd ~/moq-workspace && timeout 580 nix develop --command bash -c 'cd ~/engine-proto/relays/moq-dev-moq && QUINN_BUILD_DPDK=1 cargo build --config ../../.cargo/patches.toml --release -p moq-relay --features moq-relay/trace --target-dir target/dpdk' 2>&1 | tail -3 && cd ~/engine-proto/relays/moq-dev-moq/target/dpdk/release && cp moq-relay moq-relay-$1" < /tmp/claude-1000/-home-USER-moq-workspace/e08943cb-14b9-410d-a1a9-c7949a3550e3/scratchpad/changed
