# MoQ workspace documentation

## Current behavior

- [Experiment and analysis guide](../python/README.md) covers running benches,
  collecting traces, and interpreting artifacts and plots.
- [Instrumentation contract](../moq-trace/AGENTS.md#boundaries) describes the
  provider events, identities, and timing boundaries.

## Reference notes

- [Relay processing taxonomy](relay-processing-taxonomy.md) gives a shared
  vocabulary for comparing relay work, with examples from specific revisions.
- [Sending relay copies from dedicated Arm cores](arm-fast-path-results.md) reports what
  the BlueField-3 fast path saves in CPU and latency, and where it does not help.
- [QUIC decoder evaluation](quic-decoder-replacement.md) records the October 2026
  experiments behind the decision to keep the workspace decoder.

## Proposals

- [Cross-implementation MoQ CPU accounting](proposals/2026-10-04-cross-implementation-moq-cpu-accounting.md)
  proposes per-object CPU attribution across relays.
- [QUIC fan-out offload on BlueField-3](proposals/2026-11-29-quic-fanout-offload-bluefield3.md)
  proposes moving per-subscriber QUIC transmission to the DPA.
- [Cutting moq-dev relay CPU per copy in software](proposals/2026-12-10-moq-dev-relay-per-copy-cpu.md)
  proposes fixing the checksum, wakeup, and write overheads a BF3 profile found.
- [A fast path for fan-out on the BlueField-3 Arm cores](proposals/2026-12-21-arm-fast-path-fanout.md)
  is the full record behind those results. Its last stage, granting copies ahead of the
  object, was not built.
- [Scheduling fan-out by each subscriber's link](proposals/2026-12-24-fanout-scheduling.md)
  proposes choosing whose packets a relay sends next, tested on slow subscriber links.

When a proposal ships, update the guide that describes the current behavior.
Archive the proposal if it contains rationale or evidence worth keeping.

## Design history

- [QUIC-inclusive object metrics](archive/2026-07-31-quic-inclusive-object-metrics-design.md)
  and [artifact schema v2](archive/2026-09-30-analysis-artifact-schema-v2-design.md)
  are superseded designs.
- [Decrypted packet capture](archive/2026-10-03-pcap-decryption-design.md)
  and [socket-bounded packet lifecycles](archive/2026-10-03-socket-bounded-packet-lifecycle-design.md)
  preserve the original designs and describe how the implementations differed.
