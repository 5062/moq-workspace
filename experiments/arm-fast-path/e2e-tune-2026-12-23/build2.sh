set -e
cd /home/USER/moq-workspace; export NIX_CONFIG='extra-experimental-features = nix-command flakes'
O=relays/moq-dev-moq/target/dpdk/release; q0=$(git -C deps/quinn rev-parse HEAD); cp $O/moq-relay $O/moq-relay-keep
trap 'git -C deps/quinn checkout -q --detach $q0; mv $O/moq-relay-keep $O/moq-relay; echo restored' EXIT
git -C deps/quinn checkout -q --detach refs/probe/kf
nix develop --command just build-moq-dev-moq-dpdk 2>&1 | tail -3; cp $O/moq-relay $O/moq-relay-gather; sha256sum $O/moq-relay-*
