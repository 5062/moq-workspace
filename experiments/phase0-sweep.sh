#!/usr/bin/env bash
# Phase 0 baseline for docs/proposals/2026-11-29-quic-fanout-offload-bluefield3.md.
# Run from the workspace root after pushing HEAD: the hosts check out the
# controller's commit. A bench whose output directory exists is skipped, so a
# rerun picks up where a failed one stopped (delete a failed bench's directory).
set -u
cd "$(dirname "$0")/.."

# An op:// reference from .envrc.local is resolved by the justfile; else prompt.
if [ -z "${MOQ_TRACE_SUDO_PASSWORD:-}" ]; then
  read -rsp "sudo password for the relay hosts: " MOQ_TRACE_SUDO_PASSWORD; echo
  export MOQ_TRACE_SUDO_PASSWORD
fi

subs=subscribers=1,10,50,100,200,400
bench() {
  name=$1; shift
  if [ -d "artifacts/phase0-$name" ]; then echo "== $name: exists, skipped"; return; fi
  echo "== $name"
  nix develop --command just bench "$@" --output "artifacts/phase0-$name" 2>&1 \
    | tee "artifacts/phase0-$name.log" | grep -E 'run directory|failed|error'
}

# Fan-out on the BF3 Arm cores, then the same relay on the x86 host behind it.
bench bf3-subscribers --relay moq-dev-moq-dpdk-bf3 --hosts experiments/hosts-bf3.toml --sweep "$subs"
bench x86-subscribers --relay moq-dev-moq-dpdk,moq-dev-moq --hosts experiments/hosts.toml --sweep "$subs"
# Payload size at 100 subscribers on the BF3.
bench bf3-object-size --relay moq-dev-moq-dpdk-bf3 --hosts experiments/hosts-bf3.toml --subscribers 100 --sweep object-size=1024,16384,65536
# Untraced control: tracing overhead, and toward the Arm cores' saturation point.
bench bf3-subscribers-notrace --relay moq-dev-moq-dpdk-bf3 --hosts experiments/hosts-bf3.toml --no-trace --sweep subscribers=100,200,400,800

echo "== done"
