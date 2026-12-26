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

## Ideas

One row per idea, updated when its status or verdict changes. `AGENTS.md` has the
rules for adding one.

| Idea | Question | Status | Verdict so far | Write-up | Evidence | Code |
|---|---|---|---|---|---|---|
| `relay-cpu` | Can software alone cut moq-dev's CPU per copy? | Adopted | 15% less at 400 subscribers from three steps | [Plan and results](proposals/2026-12-10-moq-dev-relay-per-copy-cpu.md) | [`experiments/relay-cpu`](../experiments/relay-cpu) | On `main` |
| `arm-fast-path` | Does sending copies from dedicated Arm cores cut CPU and latency? | Adopted, as its own relay profile | 27–34% less CPU per copy than the ordinary relay with 8 workers. Grants ahead of the object were measured first and not built | [Results](arm-fast-path-results.md), [full record](proposals/2026-12-21-arm-fast-path-fanout.md) | [`experiments/arm-fast-path`](../experiments/arm-fast-path) | On `main`; quinn `dpa-first-transmission`, moq `arm-fast-path`, web-transport `moq-trace/arm-fast-path` |
| `dpa-offload` | Can the BlueField-3's DPA send the copies? | Parked | No measurement supports it for this relay. With headers made ready early, 8 DPA threads reach the engine's limit of 7.3 M packets/s, but [one Arm core does too](../experiments/dpa-aes/arm-early-2026-12-25.txt), for 20–55 ns more Arm time a packet | [Proposal](proposals/2026-11-29-quic-fanout-offload-bluefield3.md) | [`experiments/dpa-aes`](../experiments/dpa-aes), [`experiments/dpa-offload`](../experiments/dpa-offload) | Test programs only; workspace `doca-aes-gcm-bench`, not merged |
| `engine-seal` | Does sealing on the card's crypto engine save Arm CPU? | Active | 16–22% less Arm CPU per copy than software sealing. Keyframes, mid-stream joins, and slow links are not measured | [Results](arm-fast-path-results.md#sealing-on-the-crypto-engine-and-a-packet-cache) | [`experiments/engine-seal`](../experiments/engine-seal), [DOCA against DPDK](../experiments/dpa-aes/quic-engine-dpdk-2026-12-25.txt) | On `main`, off unless `QUINN_DPDK_ENGINE=1`; quinn `dpdk-engine-seal`. The first attempt, `doca-sealer`, is not merged |
| `link-scheduling` | Does choosing whose packets go next beat sending in turn? | Active | The gates of stages 1 and 2 passed; stage 3 is next | `docs/proposals/2026-12-24-fanout-scheduling.md` on its branch | [`experiments/link-scheduling`](../experiments/link-scheduling) | Workspace `claude/fanout-scheduling`, not merged |
| `cpu-accounting` | What does forwarding an object cost in each relay, on one boundary? | Not started | None | [Proposal](proposals/2026-10-04-cross-implementation-moq-cpu-accounting.md) | None | None |

The scripts, probe patches, and profiles behind a run are in
`experiments/<idea>/<run>/`. Where a write-up names `artifacts/<run>-setup`,
`artifacts/<run>-patches`, or `artifacts/<run>/setup`, look there. They are kept
as evidence: login names read `USER`, host names are shortened, paths point at the
original machine, and host files and logs were left out, so they need editing to run.

When a proposal ships, update the guide that describes the current behavior.
Archive the proposal if it contains rationale or evidence worth keeping.

## Design history

- [QUIC-inclusive object metrics](archive/2026-07-31-quic-inclusive-object-metrics-design.md)
  and [artifact schema v2](archive/2026-09-30-analysis-artifact-schema-v2-design.md)
  are superseded designs.
- [Decrypted packet capture](archive/2026-10-03-pcap-decryption-design.md)
  and [socket-bounded packet lifecycles](archive/2026-10-03-socket-bounded-packet-lifecycle-design.md)
  preserve the original designs and describe how the implementations differed.
