# On the DPU: build the patched relay beside the usual one, and leave the checkout as it was.
set -e
cd ~/moq-workspace; R=relays/moq-dev-moq; B=$R/target/dpdk/release; P=/var/tmp/shape-links-USER/ack-every.patch
cp -p $B/moq-relay $B/moq-relay-usual
git -C $R apply $P
trap 'git -C ~/moq-workspace/$R apply -R $P; cp -p ~/moq-workspace/$B/moq-relay-usual ~/moq-workspace/$B/moq-relay' EXIT
NIX_CONFIG='extra-experimental-features = nix-command flakes' nix develop --command just build-moq-dev-moq-dpdk 2>&1 | tail -3
cp -p $B/moq-relay $B/moq-relay-ack; sha256sum $B/moq-relay-ack $B/moq-relay-usual
