set -e
cd /home/USER/moq-workspace; export NIX_CONFIG='extra-experimental-features = nix-command flakes'
O=relays/moq-dev-moq/target/dpdk/release; m0=$(git -C relays/moq-dev-moq rev-parse HEAD); w0=$(git -C deps/web-transport rev-parse HEAD)
trap 'git -C relays/moq-dev-moq checkout -q --detach $m0; git -C deps/web-transport checkout -q --detach $w0; echo restored' EXIT
cp $O/moq-relay $O/moq-relay-step0
git -C deps/web-transport checkout -q --detach refs/probe/step2
for s in 1 2; do git -C relays/moq-dev-moq checkout -q --detach refs/probe/step$s
nix develop --command just build-moq-dev-moq-dpdk 2>&1 | tail -3; cp $O/moq-relay $O/moq-relay-step$s; done
QUINN_BUILD_DPDK=1 nix develop --command just _cargo relays/moq-dev-moq build --release -p moq-relay --target-dir target/dpdk 2>&1 | tail -3; cp $O/moq-relay $O/moq-relay-notrace
cp $O/moq-relay-step0 $O/moq-relay
sha256sum $O/moq-relay-*[0-9e]
