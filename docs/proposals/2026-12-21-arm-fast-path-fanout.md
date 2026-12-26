# A fast path for fan-out on the BlueField-3 Arm cores

Status: finished at Stage 2 on 2026-12-23. The [results](../arm-fast-path-results.md)
summarize it; this is the full record. Stages 0–2 are built. Stage 2 passes its gate
when timed on the wire without tracing, and failed it traced. Stage 3 was measured
first and not built. Stage 4 has its scaling and keyframe runs ("The final
comparison"); packet loss was set aside. Effort figures are estimates in working days.

## Objective

Find out whether sending an object's copies from a tight loop on dedicated Arm
cores, with moq-dev and Quinn kept as the slow path, shortens p99 forwarding
latency and lowers Arm CPU per copy on the BlueField-3. If it does, replace the
per-copy call into Quinn with grants made ahead of the object, which is the
part that is new.

This follows the
[offload proposal](2026-11-29-quic-fanout-offload-bluefield3.md) and competes
with the [software plan](2026-12-10-moq-dev-relay-per-copy-cpu.md): its Stage 2
overlaps that plan's step 4.

## What already exists

- **The Arm cores are the faster sender.** One Arm core builds, seals,
  header-protects, and sends a 1,274-byte packet in 1.0 µs; a DPA thread with
  the AES-GCM engine takes 3.6 µs, and seven Arm cores match the DPA path's
  peak (`experiments/dpa-aes/arm-fanout-2026-12-15.txt`). A 15-packet copy is
  therefore about 15 µs on one Arm core.
- **Quinn can account for packets it did not build.**
  `Connection::offload_stream` reserves packet numbers and records the packets
  as in flight; `offload_sent` releases the connection once they have left.
  This is one commit on the Quinn fork's branch `dpa-first-transmission`,
  checked out at `deps/quinn-dpa-offload`. Acknowledgement, loss, and retransmission pass
  against unmodified clients, including remote ones
  (`quic-offload`, `quic-hold`, `quic-remote` notes of 2026-12-15).
- **What the stack still costs per copy.** With the DPA sending a 64-packet
  copy, Quinn spends 65–76 µs against 152–166 µs when it sends itself
  (`quic-arm-cost-2026-12-15.txt`). Of the remainder, 33–40 µs is
  acknowledgements and timers and 16–19 µs is writing the stream.
- **The engine saves Arm CPU only when it is kept full.** Driven from an Arm
  core, it costs that core about 0.2 µs per 1,200-byte seal with 4,096 seals in
  flight, holds 4.7–4.9 M seals/s per core from 1 to 16,384 keys, and reached
  9.8 M/s on two cores, still limited by the cores rather than the engine. With
  one seal in flight it costs about 1.2 µs, no better than software, and a seal
  takes 1.2–2.9 µs against 0.8 µs in software (`gcm-fanout` and `gcm-open`
  notes of 2026-12-01). Each copy's plaintext must be copied in first, and
  header protection stays in software. The DOCA sealer written on 2026-12-01,
  on the `doca-sealer` branches of the Quinn and moq-dev forks and the
  workspace, seals at most 10 packets per call behind one lock: the shallow
  case.

Two consequences shape the plan:

- **The Quinn-level saving on Arm is small.** Quinn's own send costs 1.8–1.9 µs
  per packet in that harness and the tight loop 1.0 µs, nearly all of it
  AES-GCM, which is why Stage 1 also tries the engine. Most of the relay's
  gain has to come from the MoQ layer (about 35% of worker CPU) and from
  wakeups, neither of which the harness has. Only the relay can test the idea.
- **Nothing connects these pieces to the relay.** The harness drives
  `quinn-proto` directly; moq-dev, the `quinn` runtime, and the DPDK socket are
  untouched.

## Plan

### 0. Settle the base — 1 day

- [x] Commit the offload work on `dpa-first-transmission`; everything below
  builds on it. Commit the DOCA sealer to a `doca-sealer` branch, whose shim
  Stage 1's engine mode reuses.
- [x] Offload the UDP checksum to the NIC in the DPDK socket (software plan,
  step 0). The socket requests IPv4 and UDP checksum offload when the port
  offers it and writes only the pseudo-header sum (workspace `847ee15`). Both
  the BF3 scalable function and the x86 port offer it and log
  `checksum="nic"`.
- [x] Re-run `moq-dev-moq-dpdk-bf3` at 400 and 800 subscribers at those pins:
  worker CPU per copy and p99 forwarding latency. This is the baseline.

#### Baseline (2026-12-21)

Workspace `9f2f914`, phase 0's workload (16 KiB objects at 30 fps, 30 objects
per group, a 20 s window). The relay ran on winterfell02's BlueField-3, the
publisher on stark01, and the subscribers on winterfell01. Artifacts are under
`artifacts/baseline-2026-12-21-bf3-subscribers{,-notrace}`. CPU per copy is
relay CPU excluding the 1.0-core DPDK poller, divided by delivered copies per
second; all of it is tokio worker time. p99 forwarding latency is the trace's
`full_span` p99. Every copy was delivered in every run.

| Subscribers | Worker CPU per copy, untraced | Worker CPU per copy, traced | p99 forwarding latency | Phase 0, untraced | Phase 0, p99 |
| --- | --- | --- | --- | --- | --- |
| 400 | 123 µs (1.48 cores) | 217 µs | 9.95 ms | 174 µs | 12.7 ms |
| 800 | 135 µs (3.23 cores) | not captured | not captured | 187 µs | not run |

- **Per-copy CPU fell about 29% from phase 0**, more than the checksum's
  estimated 13%. Phase 0 ran on winterfell01's BlueField-3 at older pins with
  the subscribers on winterfell02, so the card, the pins, and the subscriber
  host changed as well; the drop is not all the checksum.
- **The traced 800-subscriber run failed**: LTTng discarded 24.8 M events.
  Stage 2's gate is at 400 subscribers, so the baseline above is enough for
  it.

### 1. Build-and-seal call in the Quinn fork — 5–7 days

- [x] Add `Connection::offload_build` to `quinn-proto`: `offload_stream`'s
  bookkeeping, plus writing each packet (short header, one STREAM frame,
  seal, header protection) into buffers the caller supplies. It runs under the
  connection's lock and uses the connection's own keys, so it needs no key
  export, no key-phase handling by the caller, and no hold. It is `79b4e111`
  on `dpa-first-transmission`: it appends the datagrams to one buffer and
  returns their ranges, and builds them with `poll_transmit`'s own packet
  builder and STREAM frame sizing.
- [x] Cover it with the fork's offload test: bytes on the wire equal what
  `poll_transmit` would send for the same stream data, and a withheld packet is
  resent. The peer opens and reads the packets, every packet but the last is
  the path MTU, and a withheld one is resent. The bytes are not compared with
  `poll_transmit`'s, since two connections never share keys; they share its
  code instead.
- [x] Add an `arm` mode to `experiments/dpa-aes/quic-open` that calls it from
  1–8 threads, and report stack time per copy beside the existing `stack` and
  DPA rows. On winterfell02's BlueField-3
  (`experiments/dpa-aes/quic-build-2026-12-21.txt`), `offload_build` costs
  1.39–1.44 µs per 1,452-byte packet on a thread, flat from 1 to 8 threads,
  against 2.06–2.09 µs for `poll_transmit` sending the same 54 packets. The
  stack's time per copy falls from 150–153 µs to 115–121 µs.
- [x] Let `offload_build` stop before sealing and return each packet's span,
  nonce, and key, so a caller can seal on the engine. Header protection keys do
  not change when the packet keys update, so the caller can hold them.
  `Connection::offload_build_unsealed` (`e1c94cad`) returns each datagram's
  range, header length, packet number and key phase instead of a nonce and
  key: rustls never exposes the packet key or IV, so the caller derives them
  from the TLS traffic secret and follows the key phase, as quic-open's DPA
  path already does.
- [x] Add an `engine` mode beside `arm`: each thread has its own engine
  context, posts the seals of a whole object's fan-out, applies header
  protection as they complete, and sends. Sweep 1–4 threads and seals in
  flight from 1 to 4,096, and report Arm CPU per packet and time per copy.
  On the BlueField-3 (`experiments/dpa-aes/quic-engine-2026-12-21.txt`) it
  takes 1.15–1.30 µs of Arm time per packet at depth 256, against `arm` mode's
  1.40–1.43, and 88–103 µs per copy against 106–111. Building without sealing
  is 0.72–0.78 µs of that; posting, collecting, and header protection add
  0.43–0.52 µs back. The sweep stops at 256 in flight per context: past 512 a
  context reports corrupt seals as done, though DOCA says it takes 65,536.
  **Revisited on 2026-12-25** (`quic-engine-dpdk-2026-12-25.txt`): posting in
  groups of 32 through DPDK's crypto interface, a thread is busy 1.23 µs per
  packet on 8 threads against 1.66 in software, 26% less; batched DOCA, 1.35.
  The per-copy times above were not a fair comparison; that file says why. The
  halving rule below no longer decides it. In the relay it takes
  54.5 µs a copy at 400 subscribers against 60.6 in software, once packets are
  flushed from the core's cache before posting (`../arm-fast-path-results.md`).
- [x] Gate: building and sealing cost at most 1.3 µs per packet in `arm` mode.
  If not, the fast path is no faster than `poll_transmit` and the plan stops.
  Stage 2 uses `engine` mode if, at the depth a 400-subscriber fan-out gives,
  it takes at most half of `arm` mode's Arm CPU per packet and no longer per
  copy; otherwise `arm` mode. **Passed on 2026-12-21, by decision rather than
  by the number.** `arm` mode measured 1.39–1.44
  µs, 0.09–0.14 µs over. The 1.3 µs came from `poll_transmit` at 1.8–1.9 µs a
  packet, which divided a copy's time by 64 packets where it was most likely
  54; `poll_transmit` is 2.06–2.09 µs a packet, so `arm` mode is a third
  cheaper than it, which is what the gate was meant to show. **Stage 2 uses
  `arm` mode:** `engine` mode takes 0.82–0.91 of its Arm CPU per packet, not
  half, and no depth can reach half while building alone costs more than that.

### 2. Fan-out loop in the relay — 5–8 days

This is the largest and riskiest stage, and the first that yields a relay
number.

- [x] `quinn` and `deps/web-transport`: expose one call on a send stream that
  writes a payload, runs `offload_build` into DPDK buffers, and sends them on
  the calling thread's transmit queue. `SendStream::write_chunks_now` on
  `dpa-first-transmission` (`c1a6faf4`) writes what flow control takes, builds
  the stream's packets with `offload_build`, and sends them through the
  socket's `try_send` on the calling thread, waking the driver only if data is
  left or a timer moved earlier. `QUINN_DPDK_TX_QUEUES` sets the DPDK socket's
  queue count. web-transport's trait gains the same call (`3d902b9` on
  `moq-trace/arm-fast-path`), returning `None` where a transport can't.
- [x] moq-dev: a pool of pinned threads outside Tokio, and per track a table of
  subscribers at the live edge whose group stream is open. When a frame
  completes, each thread walks its share of the table and makes that one call
  per subscriber. In `engine` mode a thread posts the seals of its whole
  share first, then protects and sends each packet as its seal completes.
  The table is per group rather than per track, since a parked stream is a
  group's stream (`rs/moq-net/src/fanout.rs` on moq-dev's `arm-fast-path`).
  A stream's share is its connection ID modulo the pool size. The pool is
  store-and-forward: it writes a frame once it is complete, where `run_group`
  forwards chunks as they arrive. It is built only with moq-net's `trace`
  feature, which already requires the workspace's forks.
- [x] One owner per subscriber. `Publisher::run_group` parks while its
  subscriber is in the table and takes it back when a write comes up short,
  the subscriber falls behind, or the stream closes. Catch-up and cancellation
  stay in `run_group`; the pool opens the next group's stream when it can. It parks only at the live edge of an
  open-ended slice. After a short write it sends the rest itself and keeps
  the stream for the rest of the group. A cancelled `run_group` drops its
  hand-back slot, and the pool then drops the stream, which resets it.
- [x] Keep the copies visible to tracing. Fast-path copies must emit the same
  object and packet events, or the workspace cannot compute forwarding
  latency. Reuse the existing events; change the contract only if that fails.
  A pool copy records the same delivery wait, clone, header encode, and
  payload write phases, and Quinn's `write_chunks_now` records its packets
  as the driver's sends do. The contract is unchanged.
- [x] Add `profiles/moq-dev-moq-dpdk-bf3-fast.toml` with the number of fast
  cores as a launch setting. `MOQ_FANOUT_CORES` lists them, 7–14 by
  default.
- [x] Run `just rs loom` and `just test` in moq-dev, then `check-all` for the
  pins. All pass. The new code has unit tests and a `run_group` test through
  the pool, not a loom model. `drop_unfinished_warns` fails about 3 runs in 40
  under `cargo test` at moq-dev's base `a1e0ca32` as well, where tests share a
  process.
- [x] Gate at 400 subscribers: p99 forwarding latency at most half the
  baseline, and worker CPU per copy at most 70% of it. Record the result
  either way. **Failed on latency on 2026-12-21, traced; CPU passed by 1 µs.
  Passed on both on 2026-12-22, untraced and timed on the wire, once the pool
  started the groups too.**

#### Gate (2026-12-21)

Workspace `de79324`, `moq-dev-moq-dpdk-bf3-fast` with four pool threads on
cores 11–14, the baseline's workload, hosts and window, measured the same
way. Artifacts are under `artifacts/stage2-2026-12-21-bf3-fast{,-notrace}`.
Every copy was delivered in both runs.

| | Baseline | Stage 2 | Mark |
| --- | --- | --- | --- |
| Worker CPU per copy, untraced | 123 µs | 85 µs: 52 tokio workers, 32 pool | ≤ 86 µs, passed |
| Worker CPU per copy, traced | 217 µs | 176 µs: 85 workers, 92 pool | |
| p99 forwarding latency, traced | 9.95 ms | 9.60 ms | ≤ 4.98 ms, failed |

- **The pool spends 32 µs on a copy**, 2 µs over the 15–30 µs expected,
  and the four threads split the work evenly (0.10 cores each
  untraced). The tokio workers still spend 52 µs per copy, against 40–50 µs
  expected for the whole copy: what is left on them (acknowledgements,
  timers, receiving the object, `run_group`'s park and hand-back) is now most
  of the cost.
- **Latency did not move because a thread writes its share one copy after
  another.** The copy's wait before it starts is a 4.8 ms median and 9.5 ms
  p99. A share is 100 subscribers, and a traced copy takes the pool 88 µs, so
  the last copy in a share starts about 8.8 ms after the frame completes. The
  pool also forwards only complete frames, where `run_group` streamed chunks
  as they arrived. Untraced, a copy takes 32 µs and the walk about 3.2 ms,
  but the latency metric needs the trace, which costs the pool 2.75 times
  the CPU.
- **A first run sent every copy through one thread** (`-one-thread`
  artifacts): the IETF control-stream adapter did not pass the connection
  ID on, so every stream landed in the first share. Traced, that thread fell
  behind by seconds and delivered 66% of the copies. moq-dev `b6ad05cd` fixes
  it.
- **What would move p99**: more pool threads, so each walks fewer copies; a
  per-copy cost nearer the build's 1.4 µs a packet (a 16 KiB copy is 12
  packets, about 17 µs); and tracing that costs the pool less, so the traced
  run is closer to the untraced one. Grants (Stage 3) remove the
  connection lock from the walk but not the serial walk itself.

**Eight pool threads** (cores 7–14, workspace `d6cac8c`, artifacts
`stage2-2026-12-21-bf3-fast8{,-notrace}`) still fail on latency:

| | Four threads | Eight threads | Mark |
| --- | --- | --- | --- |
| Worker CPU per copy, untraced | 85 µs | 81 µs: 48 workers, 33 pool | ≤ 86 µs, passed |
| p50 forwarding latency, traced | 4.91 ms | 2.75 ms | |
| p99 forwarding latency, traced | 9.60 ms | 8.43 ms | ≤ 4.98 ms, failed |

- **The start of each group now sets p99.** Split by the object's position
  in its 30-object group, the p99 wait before a copy starts is 10.4 ms for
  object 0, 7.9 ms for object 1 and 6.2 ms for object 2, then 5.2–5.8 ms
  for the rest. With four threads every position was at about 9.4 ms, so
  the walk was the limit there. The tokio workers send object 0 from
  `run_group`, which opens the group's 400 streams. They send 2.6% of the
  copies, with a 10.6 ms p99 wait. The first three positions are 10% of
  the copies, which is enough to set the p99.
- **The steady state is near the walk's cost.** A traced copy still takes
  the pool 91 µs, and 50 per thread is 4.6 ms for the last copy. Objects 3–29
  sit just above the mark. Getting under it needs the group start off the
  critical path (open the next group's streams ahead of its first object,
  or let the pool send object 0) as well as a cheaper copy.

**Group starts on the pool** (moq-dev `98bec370`, workspace `3158985`,
artifacts `stage2-2026-12-21-bf3-fast8-start{,-notrace}`): a stream may park
up to two completed frames behind, and parking behind wakes its thread, so
the pool also sends each group's first object. It still fails on latency:

| | Eight threads | Starts on the pool | Mark |
| --- | --- | --- | --- |
| Worker CPU per copy, untraced | 81 µs | 82 µs: 47 workers, 35 pool | ≤ 86 µs, passed |
| p50 forwarding latency, traced | 2.75 ms | 2.71 ms | |
| p99 forwarding latency, traced | 8.43 ms | 6.30 ms | ≤ 4.98 ms, failed |

- **Every copy now leaves from the pool**, object 0 included. Object 0's p99
  `full_span` fell from 10.4 to 7.8 ms; what is left of it is opening the
  stream on the tokio workers, which still comes before the park.
- **Most positions sit at 5.1–5.6 ms**, which is the walk: a thread starts
  about 0.15 ms after the frame completes and takes 4.8 ms over its 50
  copies at 91–95 µs each, traced. A few positions in the group (23, 24, 26,
  27) reach 11–17 ms, an occasional stall that this run cannot place.
- **Stage 2 as built does not reach half the baseline's p99.** Its floor is
  the walk's traced cost. The p99 would fall below the mark with copies
  under about 85 µs traced, or more threads than the eight cores left
  beside the poller and the tokio workers. The untraced copy costs 35 µs,
  so most of the 91 µs is the trace's per-packet events on the pool.

**End to end, untraced** (workspace `bb0fcfc`, artifacts
`e2e-2026-12-21-bf3-{baseline,fast8}-notrace`): to see whether the trace
alone fails the gate, the publisher moved to winterfell01 beside the
subscribers, so the subscriber's latency histogram (publisher stamp to
receipt, one clock) is valid. The baseline is `moq-dev-moq-dpdk-bf3` at
the same pins, where the pool is off and `run_group` sends as before. Every
copy was delivered in both runs.

| | Baseline | Stage 2, eight threads | Mark |
| --- | --- | --- | --- |
| Worker CPU per copy | 123 µs | 86 µs: 49 workers, 37 pool | ≤ 86 µs, at the mark |
| p50 end to end | 3.74 ms | 3.24 ms | |
| p99 end to end | 7.41 ms | 7.60 ms | ≤ 3.70 ms, failed |
| p99.9 end to end | 7.86 ms | 25.4 ms | |
| Max | 10.7 ms | 37.7 ms | |

- **Without the trace, Stage 2 does not lower p99 at all.** The two p99s are
  a histogram bucket apart. The untraced walk is about 1.85 ms (50 copies at
  37 µs), so most of the 7.4 ms both runs share is outside the fan-out: the
  publisher's leg, the relay's receive path, the DPDK poller, or the
  subscriber process, which runs all 400 connections on one host. These
  runs cannot tell which, because the subscriber host is not sampled.
- **The pool's tail varies between runs.** p99.9 and the maximum here are
  three times the baseline's, like the 11–17 ms spikes in the traced run,
  but a repeat (below) reached only 8.3 ms and 12.6 ms.
- **The gate fails on both measures.** Before more work on the walk, the
  shared 7.4 ms needs placing: the same pair of runs at a small fan-out
  (10 subscribers) gives the floor that the fan-out does not cause.

**The floor at 10 subscribers** (same hosts and pins, artifacts
`e2e10-2026-12-21-bf3-{baseline,fast8}-notrace`, every copy delivered):

| End to end, untraced | Baseline | Stage 2 |
| --- | --- | --- |
| p50 | 1.02 ms | 0.96 ms |
| p99 | 1.33 ms | 1.26 ms |
| p99.9 | 1.65 ms | 1.65 ms |
| Max | 2.06 ms | 2.08 ms |

- **The path without fan-out costs 1.3 ms at p99**, so about 6 ms of the
  7.4–7.6 ms at 400 subscribers grows with the number of subscribers.
- **The pool's walk does not account for it.** The floor plus the untraced
  walk (about 1.85 ms) is about 3.2 ms, under the 3.70 ms mark, yet Stage 2
  measures 7.6 ms at 400. Both relays land on the same p99, so whatever
  grows is common to them: the relay's receive, acknowledgement and
  poller work, or the single subscriber process taking 400 connections'
  12,000 objects a second. The next measurement is CPU on the subscriber
  host, or the 400 subscribers split across processes, to tell the two
  apart.

**Subscriber CPU sampled** (`--monitor-peers`, 400 subscribers, artifacts
`e2e-peers-2026-12-21-bf3-{baseline,fast8}-notrace`, every copy delivered):

| | Baseline | Stage 2 |
| --- | --- | --- |
| p50 / p99 / p99.9 / max | 3.70 / 7.47 / 7.93 / 8.52 ms | 3.11 / 7.41 / 8.32 / 12.6 ms |
| Subscriber process | 2.61 cores, busiest thread 0.05 | 2.85 cores, busiest thread 0.03 |
| Relay process | 2.47 cores | 1.99 cores |

- **The subscriber is not short of CPU on average.** It uses under 3 of winterfell01's 192
  cores, spread over its threads, and each session has its own socket and
  port, which the NIC's receive hash spreads over queues.
- **Latency spreads evenly** from the 1.3 ms floor to about 7.4 ms in both
  relays. That first read as one serial path behind the relay's send, with
  the card's switch as the suspect. Both readings were wrong (below).

**The switch is ruled out** (artifacts
`e2e-switch-2026-12-21-bf3-baseline-notrace`, the baseline at 400
subscribers, p99 7.34 ms, every copy delivered). OVS runs with
`hw-offload="true"`, and the SF's flows sit in the tc (hardware) table.
Sampled every 15 s across the run, the card's softirq time stayed at 0.001
cores, OVS's software datapath forwarded no packets, and the representor's
counters moved by one or two packets. The 529 million are older traffic.

Congestion control is not it either. In the traced 400-subscriber
baseline, sends blocked on pacing 3,718 times and on the congestion window
1,620 times in 22 s, all on 29 of the 400 connections: about 2% of copies,
not the even spread every connection shows.

**Nor is it the subscriber host's kernel receive** (artifacts
`e2e-softirq-2026-12-22-bf3-baseline-notrace`, p99 7.54 ms, every copy
delivered). Sampled every second, winterfell01's softirq time totalled at
most 0.16 cores, no core passed about 2% during the measured window, and no
core took more than 3% of the receive work. One core handling every
burst would average about 20% (6 ms, 30 times a second).

**The baseline's latency is its workers' CPU time.** An object reaches all
400 subscribers at once, and the relay's 8 tokio workers share the work:

| Baseline, 400 subscribers | Busy per worker per object | Predicted p99 | Measured p99 |
| --- | --- | --- | --- |
| Untraced, end to end | 6.2 ms | 7.5 ms with the 1.3 ms floor | 7.3–7.5 ms |
| Traced, relay only | 10.8 ms | 10.8 ms | 9.95 ms |

No shared serial path is needed: the DPDK socket sends on the calling
thread, on that thread's own NIC queue.

**Stage 2 is not explained.** Per object, untraced, each pool thread is busy
1.8 ms and each tokio worker 2.4 ms. With the floor that predicts a p99
between 3.2 ms (the pool alone) and 5.4 ms (one after the other), against
7.4–7.6 ms measured. The relay logged no DPDK drops. Two candidates:

- The pool and the tokio workers get in each other's way. The workers are not
  pinned, so they can run on the pool's cores, and both take the connection
  locks while acknowledgements arrive.
- The subscriber process needs about 90 ms of CPU per object, across its
  threads. Its average load is low, but that does not show how fast it
  spreads a burst.

**Keeping the workers off the pool's cores changes nothing** (`--relay-cpu
0-6`, artifacts `e2e-pinned-2026-12-22-bf3-fast8-notrace`, one run, every
copy delivered). The thread affinities confirm the split: workers on 0–6,
one pool thread on each of 7–14, the poller on 15.

| Stage 2, untraced | Unpinned (two runs) | Workers on 0–6 |
| --- | --- | --- |
| p50 | 3.24, 3.11 ms | 3.18 ms |
| p99 | 7.60, 7.41 ms | 7.34 ms |
| CPU per copy | 86, 82 µs | 82 µs |

The delay now looks to be after the relay. In all three runs about 12–13% of
copies form a separate bump at 6–7.5 ms, which sets the p99. The traced
Stage 2 run has no such bump at the relay: copies leave evenly from 0 to
4.8 ms after the object arrives, alike on all eight threads. Untraced, the
walk should end sooner still. That points to the subscriber process: 90 ms of
CPU per object done in about 7 ms means some 13 threads busy at once. It is
not proven, because the traced run did not measure arrival, and time the pool
spends blocked on a connection lock does not show as CPU. If it holds, the
end-to-end p99 cannot judge Stage 2, and may be capping the baseline too.

**On the wire** (2026-12-22, artifacts
`e2e-wire-2026-12-22-bf3-{baseline,fast8}-notrace`, each with its `wire.pcap`
and the `wire.py` that reads it). A header capture on winterfell01 times each
copy from the publisher's first packet of the object to the copy's last packet
at the NIC: the relay plus the network, untraced, without the subscriber
process. One run each, 400 subscribers, about 249,000 copies, all complete, no
capture drops.

| | Baseline | Stage 2 | Mark (half the baseline) |
| --- | --- | --- | --- |
| Wire p50 | 2.88 ms | 1.18 ms | |
| Wire p90 | 4.90 ms | 1.88 ms | |
| Wire p99 | 5.85 ms | 4.55 ms | ≤ 2.93 ms, failed |
| Wire p99, without each group's first object | 5.68 ms | 2.53 ms | ≤ 2.93 ms, would pass |
| Wire p99, each group's first object | 6.92 ms | 5.93 ms | |
| Wire p99.9 | 6.73 ms | 16.5 ms | |
| Subscriber's own p50 / p99 | 3.80 / 7.54 ms | 3.31 / 7.47 ms | |
| Worker CPU per copy | 123 µs | 84 µs | ≤ 86 µs, passed |

- **The pool works.** Copies leave evenly over about 2 ms, as its 1.8 ms of
  CPU per thread predicts, and the median is 2.4 times better.
- **The subscriber process hid it.** It adds 2.1 ms to Stage 2's median and
  2.9 ms to its p99, so its histogram cannot judge the relay at 400
  subscribers.
- **The first object of each group fails the gate.** Its median is 2.94 ms
  against 1.16 ms for the rest, near the baseline's 3.48 ms: its stream
  still opens on the tokio workers. It is one copy in 30, enough to set p99.
- **Rare stalls set p99.9.** Of 622 objects, one reached all 400 subscribers
  about 28 ms late and another 320 of them about 17 ms late, and now and then
  one pool thread's 50 copies are late together. The cause is not known.

**Group starts on the pool** (2026-12-22, moq-dev `86dd5aa2`, artifacts
`e2e-wire-2026-12-22-bf3-starts-{baseline,fast8}-{1,2}-notrace`). A publisher
at the live edge now parks for the group to come. Creating the group moves
everything parked into its table, and the pool opens each stream and sends the
group header with the first object. The streams are not opened before the group
exists: a peer reads each new stream's type before it accepts the next, so an
idle one would hold up every other. Same measure as above, two runs of each
relay, alternating:

| | Baseline | Stage 2 | Mark (half the baseline) |
| --- | --- | --- | --- |
| Wire p50 | 2.95, 2.94 ms | 1.20, 1.19 ms | |
| Wire p90 | 5.04, 4.99 ms | 1.89, 1.89 ms | |
| Wire p99 | 5.94, 5.81 ms | 2.65, 2.64 ms | ≤ 2.90 ms, **passed** |
| Wire p99, each group's first object | 7.32, 6.86 ms | 3.87, 3.08 ms | |
| Wire p99.9 | 7.01, 6.55 ms | 14.4, 5.08 ms | |
| Subscriber's own p99 | 7.41, 7.41 ms | 7.47, 7.34 ms | |
| Worker CPU per copy | 125, 124 µs | 84, 82 µs | ≤ 86 µs, passed |

- **Stage 2 passes on the wire at 400 subscribers**, on both marks and in both
  runs, by about 9% on p99 and 2–5% on CPU. The traced gate above failed and
  was not repeated; tracing makes the pool's copies dearer.
- **Subscribers do not see it yet.** The subscriber process's own p99 is the
  same for both relays.
- **What is left in p99** is each group's first object (median 1.8–1.9 ms
  against 1.18 ms) and the one half a period later (1.7 ms), which was slow
  before this change too. Neither has been explained.
- **The rare stalls remain** in these runs; they are explained and fixed below. In the first run one object reached all 400
  subscribers about 15 ms late, right after 128 copies of the object before it
  came about 32 ms late or more. 37 of those fell outside the script's 33.3 ms
  window, so they are missing from its percentiles; they are too few to move
  p99.

**The rare stalls: DPDK's mbuf pool** (2026-12-22, artifacts
`e2e-stall-2026-12-22-bf3-{baseline-3,fast8-3,fast8-4,rts-1,rts-2}-notrace` and
`dpdk-pool-preemption-2026-12-22`). A sampler on the card read each thread's
run time, wait for a core, and core from `/proc`, about once a millisecond.
During a stall every sending thread and the poller run flat out for up to
77 ms: they spin.

- **Cause.** All sending threads take mbufs from one `rte_mempool`, whose
  default handler (`ring_mp_mc`) assumes that no thread is preempted while it
  uses the ring; the others spin until it finishes. A tokio worker that shares
  a core with a pinned pool thread breaks that: whichever is preempted inside
  the ring waits out a 3 ms time slice, often several, while all the rest
  spin. The baseline has no pinned threads, and none of its threads waited
  2 ms for a core.
- **Test.** The same relay with DPDK's preemption-tolerant ring
  (`--mbuf-pool-ops-name=ring_mt_rts` in `QUINN_DPDK_EAL`), nothing else
  changed:

  | 400 subscribers, sampled | Default pool (two runs) | `ring_mt_rts` (two runs) | Baseline |
  | --- | --- | --- | --- |
  | Episodes of 4 ms or more with 12 or more cores busy | 3, 3 | 0, 0 | |
  | Longest episode | 55, 77 ms | none | |
  | Subscriber's own p99.9 | 37.8, 55.1 ms | 8.8, 8.4 ms | 7.9 ms |
  | Subscriber's own max | 57, 80 ms | 18, 14 ms | 8.2 ms |
  | Worker CPU per copy | 88, 89 µs | 80, 81 µs | 124 µs |

  The sampler makes the stalls more frequent; unsampled runs of the default
  pool had a p99.9 of 8.3–19 ms by the same histogram. The mechanism also
  reproduces without the relay: six threads on four cores finish under 50,000
  allocations in 10 s with the default ring and 35 million with
  `ring_mt_rts`. With a core per thread the two are within 10%.
- **What remains.** A pool thread still waits up to 10 ms, a few times a run,
  when one of the card's own daemons (`mlxlink_ext`, `clx`) lands on its core.
  That delays its 50 subscribers, not all 400. Keeping other tasks off the
  pool's cores would need a change to the card's configuration.

**With the fix** (2026-12-22, quinn `ba573998`, artifacts
`e2e-wire-2026-12-22-bf3-rts-{baseline-1,baseline-2,fast8-1,fast8-2,fast8-3,fast8-4}-notrace`).
The DPDK socket now always creates its pool with `ring_mt_rts`, for both relays.
Wire captures as above, two baseline and four Stage 2 runs, unsampled:

| | Baseline | Stage 2 | Mark |
| --- | --- | --- | --- |
| Wire p50 | 2.93, 2.94 ms | 1.18, 1.18, 1.19, 1.18 ms | |
| Wire p99 | 5.81, 5.84 ms | 2.42, 2.66, 2.90, 2.43 ms | ≤ 2.90 ms, **passed** |
| Wire p99.9 | 6.68, 6.79 ms | 3.36, 4.57, 4.28, 3.34 ms | |
| Wire max | 8.31, 7.89 ms | 6.57, 5.96, 7.95, 5.34 ms | |
| Worker CPU per copy | 123, 124 µs | 81, 80, 81, 81 µs | ≤ 86 µs, passed |

- **The long stalls are gone.** In about 1.0 million copies none took 8 ms,
  where the three runs before the fix had maxima of 12 to over 33 ms. p99.9 is
  now below the baseline's.
- **One run passes p99 by a hair**: 2.897 ms against 2.903 ms. Its slow copies
  are group starts and scattered objects that took 3–8 ms, not one long stall. Why
  that run had more of them is not known.
- **The baseline is unchanged** by the new pool.

Expected, from the profile and the notes above: 15–30 µs per copy on the fast
cores, 40–50 µs of Arm CPU per copy in all, and p99 of 1.5–3 ms on four fast
cores against the baseline's 9.95 ms.

### 3. Grants — not built

Stage 2 still takes each connection's lock and reserves packets after the
object arrives. Stage 3 removes both.

- [ ] Before each object, the slow path writes a row per subscriber: a
  packet-number range, a byte credit within the congestion window, the keys,
  and an expiry at the object's delivery deadline.
- [ ] The fast path sends from rows without the connection lock and returns one
  completion per copy; Quinn records those in a batch.
- [ ] `offload_sent`'s hold becomes the owner flag: Quinn claims a row to
  retransmit, send control frames, or revoke the grant.
- [ ] Measure the difference from Stage 2: time on the object's critical path,
  and waits between the fast path and acknowledgement processing.

The row format is close to the 64-byte ring entry the DPA sender already
reads, so the same grants could feed the DPA later.

**Measured before building** (2026-12-22, artifacts
`e2e-probe-2026-12-22-bf3-{fast8-1,fast8-2,nowake-1,nowake-2}-notrace`, probe in
`e2e-probe-2026-12-22-patches`). Timers inside `write_chunks_now`, 400
subscribers, 8 pool threads, 15 packets per copy. They add about 5 µs to the
relay's CPU per copy, so the steps are slightly overstated. Means of two runs:

| Step on the pool thread | µs per copy | With grants |
| --- | --: | --- |
| Wait for the connection lock | 0.2 | gone |
| Write to the stream | 1.0 | mostly stays |
| Reserve packet numbers, start packets | 2.6 | moves before the object |
| Copy the payload into packets | 2.2 | stays |
| Record the packets as sent | 6.3 | moves after the object |
| Seal | 13.1 | stays |
| Send through DPDK | 8.3 | stays |
| Check timers, wake the driver | 1.4 | may go |
| Whole call | 36.8 | |

- **The lock is not a cost.** At most 0.1% of copies found it held, and the
  median wait is 0.15 µs. Rare waits reach 0.9 ms.
- **The bookkeeping is the most grants could take off the object's critical
  path:** about 9 µs per copy, a quarter of the call. Over a thread's 50 copies
  that is an estimated 0.45 ms for the last one, against a wire p99 of
  2.4–2.9 ms. It moves the work rather than removing it, so CPU per copy should
  not fall much.
- **Not waking the driver makes things worse.** 98% of copies wake the
  connection's driver, nearly all to arm the loss timer. With those wakeups
  left out (unsafe, since a lost tail then has no timer), Tokio's CPU rose from
  46 to 62 µs per copy. The likely reason is that the driver then runs more
  often on fewer acknowledgements at a time; this was not checked.

**Under harder loads** (2026-12-22, artifacts
`e2e-load-2026-12-22-bf3-{s400-1,s800-1,s1600-1,t4-2,t4-3,k128-1,k128-2,loss1-1}-notrace`,
probe and scripts in `e2e-load-2026-12-22-patches`). The same timers, plus the
wait for the lock in the connection's driver, which processes acknowledgements.
Means per call, or both runs where there are two:

| Load | Copy, µs | Pool waits, µs | Bookkeeping, µs | Driver waits, µs | Driver finds it held |
| --- | --: | --: | --: | --: | --: |
| 400 subscribers | 39.2 | 0.19 | 8.8 | 0.43 | 0.9% |
| 800 subscribers | 40.1 | 0.30 | 9.3 | 0.42 | 0.5% |
| 1,600 subscribers | 41.4 | 0.33 | 10.4 | 1.16 | 0.5% |
| 200 subscribers, 4 tracks each | 38.7, 38.1 | 0.42, 0.46 | 9.2, 9.1 | 1.15, 1.08 | 2.6%, 2.5% |
| 200 subscribers, 128 KiB objects | 283, 279 | 0.28, 0.27 | 64.3, 64.8 | 1.99, 1.89 | 1.5%, 1.6% |
| 400 subscribers, 1% loss | 37.5 | 0.20 | 8.4 | 0.41 | 0.8% |

- **The lock stays idle.** The pool found it held for at most 0.6% of copies and
  spent at most 1.2% of a copy waiting. The driver's worst mean wait is 2 µs.
  All of a connection's tracks belong to one pool thread, so pool threads never
  wait for each other.
- **The tails are rare.** The pool's p99.9 wait is about 45 µs with four tracks
  and the driver's is about 290 µs with 128 KiB objects, one copy's length.
  A few waits per run reach 3–15 ms, probably a preempted holder.
- **Bookkeeping is 22–25% of a copy in every case**, so it is all that grants
  could take off the critical path. For 128 KiB objects that is an estimated
  1.6 ms for the last of a thread's 25 copies.
- **The loss was injected** by spoiling the tag of 1% of the relay's packets, so
  subscribers discard them. Bursts were not tried.
- **1,600 subscribers looked overloaded, with a p99.9 of 524 ms.** That was the
  backlog from everyone joining at once; see "1,600 subscribers" under Stage 4.

**Conclusion: do not build grants to remove the lock.** They would move a
quarter of a copy's work off the critical path and leave CPU per copy about the
same. Decided on 2026-12-23, with the final comparison in hand: stop at Stage 2.

**Larger packets do not help much either** (2026-12-22, artifacts
`e2e-mtu-2026-12-22-bf3-{baseline,baseline-mtu,fast8,fast8-mtu}-{1,2}-notrace`,
profiles in `e2e-mtu-2026-12-22-setup`). moq-dev leaves path MTU discovery off,
so every relay number here is for 1,200-byte packets. Turned on with
`MOQ_SERVER_QUIC_MTU_DISCOVERY=true` it works through the DPDK socket. Two
interleaved runs each at 400 subscribers, 16 KiB objects, no packet capture:

| | Baseline | Baseline, discovery | Stage 2 | Stage 2, discovery |
| --- | --- | --- | --- | --- |
| Packets at the subscriber host | 4.22, 4.23 M | 3.41, 3.42 M | 4.51, 4.50 M | 3.68, 3.67 M |
| Worker CPU per copy | 123, 124 µs | 119, 120 µs | 81, 81 µs | 79, 79 µs |
| Subscriber p99 | 7.4, 7.5 ms | 7.6, 7.5 ms | 7.3, 7.3 ms | 7.5, 7.4 ms |

- 18–19% fewer packets saves 2–3% of the CPU, so most of a copy's cost does not
  follow the packet count.
- The subscriber's latency does not change over the default 20 s window, which
  hides small gains in the relay (see "The window starts too early" under
  Stage 4). Latency on the wire was not measured.
- Discovery stays off in the profiles, which keeps the numbers above comparable.

### 4. Evaluation — 5 days or more

- [x] 100 to 1,600 subscribers, with the software plan's relay as the
  baseline, not today's. "The final comparison" below is the result; the rounds
  before it had a slower subscriber or a starved receive task.
- [ ] Loss at the subscribers, which moves copies back to the slow path. Set
  aside for now.
- [x] A workload with periodic large keyframes. "The final comparison" below.

**1,600 subscribers** (2026-12-22, artifacts
`e2e-scale-2026-12-22-bf3-s1600-{warm-fast8-1,warm-baseline-1,warm-baseline-2,warm-baseline-w15-1,warm-baseline-w15-2,g5-fast8-1}-notrace`,
profile and scripts in `e2e-scale-2026-12-22-setup`). 48,000 copies are due each
second. Measured for 20 s after a 15 s warm-up; CPU leaves out the poller:

| | Baseline, 8 workers | Baseline, 15 workers | Stage 2, 8 workers + 8 pool |
| --- | --- | --- | --- |
| Runs | 2 | 2 | 1 |
| Copies delivered per second | 2,757, 4,620 | 48,000, 47,999 | 48,002 |
| Relay CPU, cores | 7.5, 7.5 | 7.5, 7.6 | 3.9 |
| CPU per copy | not meaningful | 156, 159 µs | 80 µs |
| Subscriber p50 | 18, 20 s | 9.8, 10.1 ms | 6.2 ms |
| Subscriber p99 | 28, 30 s | 22.5, 22.5 ms | 23.9 ms |
| Subscriber p99.9 | 31, 31 s | 51, 48 ms | 50 ms |

- **The baseline with 8 workers collapses.** Carrying 1,600 takes it about 7.5
  cores, which is all that 8 workers give. The join backlog puts it behind and it
  never catches up: it sends 2–3 Gbit/s, of which about 0.4–0.6 arrives as
  complete objects. Where the rest goes was not looked into.
- **With 15 workers the baseline keeps up**, at twice Stage 2's CPU. Stage 2's
  median is about 40% lower; the tails are the same.
- **Both relays fall behind while subscribers join.** All 1,600 subscribe within
  a second. Stage 2 delivers objects up to 5.5 s late and recovers 8–10 s after
  the start; the baseline with 15 workers recovers a little sooner.
- **What slows Stage 2's recovery is not known.** Its threads are far from busy.
  The subscriber host's NIC dropped 881,000 packets in the first seconds, but
  groups of 5 objects instead of 30, so less to catch up on, cut that to 41,000
  and recovery took as long.

**The window starts too early.** The default 1 s warm-up measures the joins. At
400 subscribers too, the subscriber's own latency falls for the first 10–15 s
while latency on the wire is flat from the start, so the cause is on the
subscriber host; it was not found. Sliced from the 400-subscriber `rts` and `mtu`
runs above (4 baseline and 6 Stage 2, discovery off):

| Subscriber's own latency, ms | Baseline | Stage 2 |
| --- | --- | --- |
| p50 / p99, 1–8 s after the first delivery | ~4.5 / 7.6–7.9 | ~4.5 / 7.5–7.8 |
| p50, 15–23 s | 3.28–3.41 | 2.72–2.85 |
| p99, 15–23 s | 6.03–6.49 | 4.92–5.31 |

So the 7.4 ms p99 that both relays share in the sections above is mostly the
unsettled start. Once settled, Stage 2's gain reaches the subscriber.

**For the rest of Stage 4:** warm up for 15 s, and give the baseline the fewest
workers that keep up. 15 lets both relays use the whole card but costs the
baseline CPU.

**Scaling, 100 to 1,600 subscribers** (2026-12-22, artifacts
`e2e-stage4-2026-12-22-bf3-{baseline,fast8}-s{100,200,400,800,1600}-{1,2,3}-notrace`,
hosts file, profile, and scripts in `e2e-stage4-2026-12-22-setup`). 16 KiB objects
at 30 fps, a 15 s warm-up, then 20 s measured. Three rounds with the order
alternating, all from one relay binary. The baseline is today's relay with NIC
checksums and 15 workers; Stage 2 has 8 workers and 8 pool threads. Each cell is
the median of three runs, baseline / Stage 2:

| Subscribers | Relay cores, without the poller | CPU per copy, µs | Subscriber p50, ms | p90, ms | p99, ms | p99.9, ms |
| --: | --: | --: | --: | --: | --: | --: |
| 100 | 0.42 / 0.26 | 140 / 88 | 1.57 / 1.59 | 1.93 / 1.93 | 2.26 / 2.36 | 3.8 / 4.0 |
| 200 | 0.82 / 0.49 | 137 / 82 | 2.10 / 2.02 | 2.65 / 2.52 | 3.28 / 3.18 | 5.1 / 4.8 |
| 400 | 1.65 / 0.95 | 138 / 80 | 3.11 / 2.65 | 4.19 / 3.57 | 7.08 / 4.78 | 15.2 / 6.6 |
| 800 | 3.53 / 1.92 | 147 / 80 | 5.18 / 3.74 | 7.54 / 5.96 | 13.5 / 12.6 | 36.7 / 36.2 |
| 1,600 | 7.57 / 3.82 | 158 / 80 | 9.96 / 6.09 | 14.9 / 10.6 | 22.5 / 21.8 | 50.9 / 50.3 |

- **Every copy was delivered in every run**, and neither relay logged a DPDK drop.
- **Stage 2's CPU per copy stays at 80 µs from 400 subscribers up; the baseline's
  rises from 138 to 158 µs.** Stage 2 needs 37% less CPU at 100 subscribers and
  50% less at 1,600.
- **Its latency gain grows with the fan-out:** the median is the same at 100
  subscribers and 15%, 28%, and 39% lower at 400, 800, and 1,600.
- **The tail does not improve from 800 subscribers up.** p99 and p99.9 are within
  the spread between runs. Whether the relay or the subscriber host sets them was
  not measured: there was no capture on the wire. At 400 the baseline's p99 varied
  from 5.0 to 8.2 ms, so that row's gain is uncertain.
- **The 15 workers cost the baseline CPU.** At 400 subscribers it takes 138 µs a
  copy against 123 µs with 8 workers, where Stage 2's saving is 35%, not 42%. At
  1,600 the baseline with 8 workers does not keep up.

**The improved baseline** (2026-12-22, artifacts
`e2e-stage4b-2026-12-22-bf3-{w8,w10,w12,w15,fast8}-step3-s*-notrace`, scripts and
profiles in `e2e-software-2026-12-22-setup`). Steps 1 and 2 of the
[software plan](2026-12-10-moq-dev-relay-per-copy-cpu.md) are built, and step 3 is
a log filter in both profiles; that plan has the saving of each. Both relays run
the same improved binary. The baseline ran with 8 to 15 workers, and each row
takes the fewest that kept up in all three runs. Same workload and medians of
three as above, baseline / Stage 2:

| Subscribers | Baseline workers | Relay cores, without the poller | CPU per copy, µs | Subscriber p50, ms | p90, ms | p99, ms | p99.9, ms |
| --: | --: | --: | --: | --: | --: | --: | --: |
| 100 | 8 | 0.33 / 0.26 | 112 / 86 | 1.56 / 1.52 | 1.88 / 1.85 | 2.29 / 2.49 | 3.6 / 4.2 |
| 200 | 8 | 0.63 / 0.47 | 105 / 79 | 2.10 / 1.95 | 2.72 / 2.46 | 3.24 / 3.11 | 5.3 / 5.0 |
| 400 | 8 | 1.25 / 0.91 | 104 / 76 | 3.24 / 2.52 | 4.65 / 3.51 | 5.57 / 4.78 | 12.6 / 6.8 |
| 800 | 8 | 2.71 / 1.84 | 113 / 77 | 6.16 / 3.64 | 9.31 / 5.70 | 17.8 / 11.8 | 39.8 / 35.7 |
| 1,600 | 10 | 6.21 / 3.71 | 129 / 77 | 11.8 / 5.77 | 17.3 / 10.2 | 24.1 / 21.8 | 43.0 / 54.5 |

CPU per copy of the improved baseline by worker count, µs:

| Subscribers | 8 workers | 10 | 12 | 15 |
| --: | --: | --: | --: | --: |
| 100 | 112 | | | 145 |
| 200 | 105 | | | 132 |
| 400 | 104 | | | 130 |
| 800 | 113 | | | 137 |
| 1,600 | 121 in one run, collapsed in the other | 129 | 137 | 148 |

- **Stage 2 needs 23%, 25%, 27%, 32%, and 40% less CPU per copy** at 100 to 1,600
  subscribers. These replace the 37–50% above, most of which compared against a
  baseline with more workers than it needed.
- **The worker count matters more than the fixes.** At 400 subscribers 15 workers
  cost 25% more CPU per copy than 8; why was not measured.
- **The fixes help Stage 2 less**, 3–5% against 15% for the baseline with 8
  workers at 400 subscribers, since the pool skips most of the work they remove.
- **The median latency gain holds:** 22%, 41%, and 51% lower at 400, 800, and
  1,600. More workers bring the baseline's median down a little (5.57 ms at 800,
  10.9 ms at 1,600, both with 15) for more CPU.
- **p99 is lower at 800** (10.2–13.8 ms against 16.3–17.8 ms), **not at 1,600.**
  With 15 workers the baseline's range at 800, 13.5–16.8 ms, overlaps Stage 2's.
- **Every copy was delivered** in every run in the first table. One Stage 2 run at
  800 logged a DPDK drop.
- Stage 2's own split of 8 workers and 8 pool threads was not tuned the same way.
  Fewer than 8 baseline workers were not tried, so the baseline may improve
  further at small fan-outs.

**What sets the tail at 1,600 subscribers** (2026-12-22, artifacts
`e2e-tail-2026-12-22-bf3-{w10,fast8}-{1,2}-s1600-notrace`, each with `wire.pcap`
and what `wiretail.py`, `slowsubs.py`, and `publisher.py` in
`e2e-tail-2026-12-22-setup` read from it). A 15 s header capture on winterfell01
in the settled part of each run, no capture drops, about 712,000 copies per run.
The wire time runs from the publisher's first packet of an object to the copy's
last packet at the subscriber host. Two runs each:

| ms | Baseline, 10 workers | Stage 2 |
| --- | --- | --- |
| Wire p50 | 11.0, 11.1 | 4.2, 4.2 |
| Wire p90 | 16.1, 16.2 | 7.2, 7.1 |
| Wire p99 | 20.3, 21.2 | 10.8, 11.0 |
| Wire p99.9 | 23.5, 24.6 | 13.5, 19.2 |
| Subscriber's own p50, same seconds | 11.8, 11.9 | 5.9, 6.1 |
| Subscriber's own p99, same seconds | 23.3, 25.2 | 21.5, 24.4 |

- **Stage 2 halves the relay's p99 at 1,600 subscribers too.** The equal tails in
  the tables above come from the subscriber host.
- **Stage 2's tail is added after the packets arrive.** Its p99 is 11–13 ms higher
  at the subscriber than on the wire; the baseline's is 3–4 ms higher. The
  publisher is not the cause: its objects start within 1.7 ms of a steady 30 a
  second and leave in under 0.2 ms.
- **The subscriber host is not short of CPU.** Its bench threads ran on 11–13 of
  192 CPUs and waited about 1 µs for one, softirqs took 0.9–1.5 cores with no CPU
  above 4%, and no packet was dropped. That leaves the bench subscriber itself,
  one tokio runtime with 192 workers for all 1,600 connections. What in it waits
  was not found.
- **On the wire, Stage 2's slowest 1% are whole objects**: 5% of the objects hold
  83–92% of them. The first object of a group is the slow one, with a median of 8 ms
  against 4.1 ms.
- **The baseline's slowest 1% are the same few subscribers**: 5% of them hold
  87–97%. Their copies leave in two parts over 5 ms apart, in most objects for
  30 and 64 of the 1,600. Why was not looked into.

The subscriber's p99 therefore cannot judge the relay at 1,600 subscribers, as at
400. The next section fixes it.

**With the fixed subscriber** (2026-12-22, artifacts
`e2e-stage4c-2026-12-22-bf3-{w8,w10,fast8}-s*-notrace`, scripts in
`e2e-shard-2026-12-22-setup`). The bench client added most of the tail itself, in
two ways. Medians at 1,600 subscribers on Stage 2, from
`e2e-alloc-2026-12-22-bf3-*` and the runs above:

| Bench client | p50, ms | p99, ms | Runs |
| --- | --: | --: | --: |
| glibc's allocator, one tokio runtime | 5.8 | 22 | 3 |
| glibc's allocator, a runtime per CPU | 4.6–4.8 | 28–889 | 2 |
| jemalloc, one tokio runtime | 5.6 | 14–15 | 2 |
| jemalloc, a runtime per CPU | 4.6 | 12 | 4 |
| On the wire, for comparison | 4.2 | 11 | 2 |

With glibc's allocator the client's threads stalled together by 50 ms and more
every few seconds. Why is not known: keeping glibc from returning memory did not
stop it, and jemalloc causes more page faults and TLB shootdowns, not fewer. The
client now uses jemalloc and deals its connections out to a runtime per CPU.

The whole comparison again, with the relays, workload, and worker counts of "The
improved baseline". Medians of three, baseline / Stage 2:

| Subscribers | Baseline workers | Relay cores, without the poller | CPU per copy, µs | Subscriber p50, ms | p90, ms | p99, ms | p99.9, ms |
| --: | --: | --: | --: | --: | --: | --: | --: |
| 100 | 8 | 0.32 / 0.25 | 107 / 84 | 1.29 / 1.02 | 1.65 / 1.23 | 1.90 / 1.52 | 2.1 / 4.1 |
| 200 | 8 | 0.62 / 0.47 | 103 / 79 | 1.87 / 1.26 | 2.59 / 1.61 | 2.98 / 1.95 | 3.4 / 2.3 |
| 400 | 8 | 1.27 / 0.95 | 105 / 80 | 3.05 / 1.72 | 4.59 / 2.39 | 5.37 / 3.38 | 6.4 / 6.1 |
| 800 | 8 | 2.71 / 1.96 | 113 / 82 | 5.77 / 2.69 | 8.78 / 4.13 | 9.96 / 6.09 | 12.2 / 13.0 |
| 1,600 | 10 | 6.19 / 3.66 | 129 / 76 | 11.0 / 4.59 | 16.0 / 7.47 | 19.7 / 11.7 | 25.4 / 23.3 |

- **Stage 2 lowers the subscriber's p99 at every size**, by 20%, 35%, 37%, 39%, and
  41% from 100 to 1,600 subscribers, and no two runs of the relays overlap. The
  median is 21% to 58% lower.
- **It needs 22%, 23%, 24%, 28%, and 41% less CPU per copy.** At 400 and 800 that is
  3–4 points less than with the old client, because Stage 2 itself costs 5–7% more
  there. Why was not looked into.
- **p99.9 is not better**: worse at 100 subscribers, the same from 400 up.
- **No group was cut short in any run.** Four of the six runs at 1,600 logged one
  burst of 869 to 4,545 packets from the subscribers dropped at a full receive
  queue in the relay (`rx_inbox_full`). Such bursts were rare with the old client.
- These replace the subscriber latencies in the sections above, all taken with the
  old client. Their wire times and CPU stand.

**Large keyframes** (2026-12-22, artifacts
`e2e-keyframe-2026-12-22-bf3-{w8,w10,w15,fast8}-{kf,flat}-s*-notrace`, scripts in
`e2e-keyframe-2026-12-22-setup`). Each group opens with a 126,030-byte keyframe and
29 objects of 12,603 bytes follow, ten to one at the byte rate of the 16 KiB runs.
`moq-trace bench --keyframe-size` sets it, and the subscriber times keyframes apart
from the rest. Otherwise as above. Medians of three, baseline / Stage 2:

| Subscribers | Baseline workers | CPU per copy, µs | Keyframe p50, ms | Keyframe p99, ms | Other objects p50, ms | Other objects p99, ms |
| --: | --: | --: | --: | --: | --: | --: |
| 100 | 8 | 110 / 85 | 5.5 / 3.7 | 9.2 / 5.8 | 1.16 / 0.83 | 1.8 / 1.3 |
| 400 | 8 | 112 / 83 | 23.9 / 8.7 | 41.9 / 15.1 | 2.82 / 1.29 | 5.6 / 2.4 |
| 1,600 | does not keep up | – / 78 | – / 38.3 | – / 81.8 | – / 3.96 | – / 35.7 |

The same with every object 16 KiB, one run each, where the first object of a group
stands in for the keyframe:

| Subscribers | Baseline workers | First object p50, ms | p99, ms | Other objects p50, ms | p99, ms |
| --: | --: | --: | --: | --: | --: |
| 100 | 8 | 1.49 / 1.29 | 2.1 / 1.8 | 1.26 / 1.00 | 1.8 / 1.4 |
| 400 | 8 | 3.57 / 2.46 | 6.8 / 5.2 | 3.01 / 1.70 | 5.1 / 3.1 |
| 1,600 | 10 | 12.7 / 9.0 | 27.0 / 25.2 | 11.3 / 4.5 | 22.3 / 9.7 |

- **At 1,600 subscribers only Stage 2 keeps up**, until the baseline receives on a
  thread of its own ("Why the publisher waits" below). Stage 2 delivered 47,917–47,999 of the
  48,000 copies due a second in all three runs. The baseline with 10 workers
  collapsed in one run (10,472 a second) and lagged in two (47,839 and 47,853, with
  a keyframe p50 of 127 ms and p99 of about 300 ms). With 15 workers it fell behind
  in all three (14,525–44,595).
- **Its keyframe latency is lower at 100 and 400**, by 32% and 64% at the median and
  37% and 64% at p99, with no overlap between runs. The gap is much wider than for
  equal objects.
- **A keyframe also delays the objects behind it at 1,600.** Their p99 on Stage 2 is
  36 ms against 9.7 ms without keyframes; at 400 it is no worse.
- **CPU per copy hardly changes**: 23% and 26% less than the baseline at 100 and 400.
- **Both relays drop acknowledgements at 1,600**, 10,701 to 37,191 a run on the
  baseline and about 12,000 on Stage 2, at a full receive queue. What it costs was
  not measured.
- "What a keyframe waits for" below explains the 38 ms on Stage 2.

**What a keyframe waits for** (2026-12-22, artifacts `e2e-kfwait-2026-12-22-bf3-*`,
scripts, probe patch and drop counts in `e2e-kfwait-2026-12-22-setup`). A throwaway
probe in quinn timed every keyframe copy the pool sent, from the first copy's start.
At 1,600 subscribers, two runs with 8 pool threads and one with 12; at 400, one with 8:

| Subscribers, pool threads | One copy's send call, ms | Last byte sent, p50 / p90, ms | Each thread's last copy starts, ms | Received, p50 / p90, ms |
| --: | --: | --: | --: | --: |
| 400, 8 | 0.22 | 6.4 / 11.3 | 12 | 8.7 / 13.6 |
| 1,600, 8 | 0.22 | 25.6 / 46.4 | 50–52 | 34.6–41.9 / 56.6–64.0 |
| 1,600, 12 | 0.23 | 18.7 / 33.2 | 34–38 | 34.1 / 66.6 |

- **In the relay a keyframe waits for its turn on the thread.** 200 copies of 0.22 ms
  each fill a pool thread for about 50 ms. The connection lock costs at most 0.05 ms
  at p99.
- **The congestion window is not the limit.** It let at least 99.9% of the copies out
  whole with 8 threads and 99.3% with 12. The rest had windows of 9–125 KB, as after
  loss, and mostly took 25–120 ms more.
- **More threads send sooner, but the subscribers' times hardly show it.** Without the
  probe, 10 and 12 threads gave a keyframe p50 of 34–40 ms and a p99 of 113–128 ms,
  against 38–41 and 73–120 ms with 8. Other objects' p50 fell from 4.0 to 3.2 ms with
  12. CPU per copy did not change at 1,600; at 400 it rose from 83 to 98 µs (one run).
  "Where the rest of the time goes" below finds what hid the gain.
- **The subscriber host drops packets in some keyframes.** Its port ran out of receive
  buffers in 1 of 37 seconds with 8 threads and 6 of 37 with 12, up to 23,000 packets a
  second, and never with equal objects or at 400.
- **The subscriber host does not cause the baseline's failure at 1,600.** Three more runs counted the drops: with
  10 workers it collapsed in one and lagged in one with none dropped, and with 15 it
  fell behind with drops in a single second. That makes 2 collapses in 5 runs at 10
  workers and none of 4 keeping up at 15.

**Where the rest of the time goes** (2026-12-22, artifacts `e2e-kfsub-2026-12-22-bf3-*`,
scripts in `e2e-kfsub-2026-12-22-setup`). Header captures at the subscriber host, 11 or
12 keyframes each, show when the publisher finished sending a keyframe and when each copy
was whole in the kernel. Medians in ms, one row per capture:

| Subscribers, relay | Receive ring | Publisher sends it | Then until the copy is whole | Whole, from the start | Subscriber has it |
| --- | --: | --: | --: | --: | --: |
| 100, baseline 8 workers | 1,024 | 0.4 | 4.5 | 5.2 | 5.6 |
| 100, Stage 2 | 1,024 | 0.4 | 2.5 | 3.0 | 3.7 |
| 400, baseline 8 workers | 1,024 | 0.4 | 23.0 | 24.3 | 24.4 |
| 400, Stage 2 | 1,024 | 0.5 | 7.2 | 8.0 | 8.8 |
| 1,600, baseline 10 workers | 1,024 | 0.4 | 45.1 (p90 233) | 45.4 | 45.1 |
| 1,600, Stage 2 | 1,024 | 10.5 | 28.8 (p90 49) | 38.2 | 39.3 |
| 1,600, Stage 2 | 1,024 | 13.1 | 27.9 | 39.6 | 41.9 |
| 1,600, Stage 2 | 8,192 | 14.1 | 27.3 | 39.7 | 41.9 |
| 1,600, Stage 2 | 8,192 | 7.1 | 30.4 | 37.5 | 39.9 |
| 1,600, Stage 2, 12 threads | 1,024 | 14.3 | 20.2 | 32.2 | 36.2 |
| 1,600, Stage 2, 12 threads | 8,192 | 1.1 | 23.4 | 28.0 | 33.0 |

- **The missing time is before the relay's send, not after it.** With Stage 2 at 1,600
  the publisher sends 13–100 KB, then waits for the relay's acknowledgements, some of
  them 3–8 ms apart. The keyframe reaches the relay 7–14 ms late in five of the six
  captures. The pool starts on a frame only once it is complete, so every copy waits.
- **The baseline's one capture at 1,600 shows no such wait**: the publisher's window took
  the whole keyframe at once. "Why the publisher waits" below looks into it.
- **The subscriber host adds 1–2 ms with 8 threads and 4–5 ms with 12**, so it does start
  to fall behind at 12.
- **A larger ring stops the drops.** With 8,192 there were none in nine runs. Without
  a capture, keyframe p99 was 71–73 ms with 8 threads and 83–84 ms with 12, two runs
  each. Medians did not change, and the baseline with 10 workers still collapsed in one
  of two runs. The host is back at 1,024; keyframe p99s at 1,600 above include drops.
- **More threads do help.** Counted from the publisher's last packet, 12 threads bring
  the median copy in at 20–23 ms against 27–30 with 8.
- **Grants are worth more here than estimated at 400, but come third.** A quarter off
  each send call would take an estimated 7 ms off the median keyframe at 1,600. More
  threads gain about as much with a setting, and the publisher's wait costs up to 14 ms.

**Why the publisher waits** (2026-12-23, artifacts `e2e-pubwait-2026-12-23-bf3-*`, probe,
experiment and scripts in `e2e-pubwait-2026-12-23-setup`). A throwaway probe followed the
publisher's packets through the relay at 1,600 subscribers with large keyframes. One task,
quinn's endpoint driver, empties the receive queue (8,192 packets) for every connection,
as one of the thousands of tasks on the Tokio workers.

- **The endpoint driver does not get its turn.** In Stage 2, from 2 to 8 ms after a
  keyframe's first packet, it ran 6–13% of the time while the queue grew from about 360
  to 700 packets. The publisher's packets waited there for up to 9 ms, so their
  acknowledgements were late and the publisher's window stayed shut. What fills the
  workers was not measured; connection drivers take only about 1 of the 8.
- **The baseline has it worse, but later.** Its queue passes 4,000 packets 30 ms after a
  keyframe. Once it is full, acknowledgements are dropped.

An experiment gave the endpoint driver a thread of its own in both relays. Same binary,
large keyframes, 1,600 subscribers, one row per run:

| Relay | Receives on | Copies/s of 48,000 | CPU per copy, µs | Keyframe p50 / p99, ms | Other objects p50 / p99, ms |
| --- | --- | --: | --: | --: | --: |
| Baseline, 10 workers | Tokio workers | 47,755 | 146 | 82.8 / 340 | 14.4 / 226 |
| Baseline, 10 workers | Tokio workers | 10,055 | collapsed | – | – |
| Baseline, 10 workers | its own thread | 47,872 | 124 | 75.5 / 125 | 10.8 / 51 |
| Baseline, 10 workers | its own thread | 47,978 | 125 | 76.6 / 127 | 10.8 / 63 |
| Baseline, 10 workers | its own thread | 48,142 | 124 | 75.5 / 124 | 10.8 / 53 |
| Stage 2 | Tokio workers | 47,943 | 79 | 41.4 / 108 | 4.0 / 39 |
| Stage 2 | Tokio workers | 48,001 | 78 | 33.3 / 67 | 4.0 / 32 |
| Stage 2 | its own thread | 47,996 | 87 | 38.3 / 91 | 4.2 / 31 |
| Stage 2 | its own thread | 47,998 | 83 | 32.0 / 84 | 4.1 / 26 |

- **The baseline stops collapsing**: no dropped packets and full delivery in three runs of
  three, and 13% less CPU per copy than its runs that kept up. Its collapse at 1,600 was
  this starvation, not a limit of the ordinary path, so it must not count for Stage 2.
- **Stage 2 still leads**, by about half at the keyframe median (32–38 against 76 ms) and
  about 30% in CPU per copy (83–87 against 124 µs), less than the 45% taken from the
  baseline without the thread.
- **It does not clearly help Stage 2.** The queue wait falls below 0.5 ms, but the
  publisher's connection then waits up to 7 ms for its own turn on a worker, and one of
  the two runs still shows the publisher's pauses. Keyframe times stay within the spread
  between runs, and CPU per copy rises by about 8%.
- "With the receive thread" below repeats the comparison with the thread in both relays.

**With the receive thread** (2026-12-23, artifacts
`e2e-recv-2026-12-23-bf3-{w8,w12,fast8}-{flat,kf}-s*-{1,2,3}-notrace`, scripts in
`e2e-recv-2026-12-23-setup`). Quinn `c055b0f7` drives every endpoint on a DPDK socket
from a thread of its own, so both relays have it. The baseline now keeps up at every
size with 8 workers; 12 make it faster at 1,600 and cost more CPU. Three interleaved
rounds, 15 s warm-up, 20 s measured, receive ring 1,024. Every run delivered at least
99.7% of the copies due, with no acknowledgement dropped at the relay. Medians,
baseline / Stage 2, CPU without the poller:

| Equal objects, 16 KiB | Baseline workers | CPU per copy, µs | p50, ms | p99, ms |
| --: | --: | --: | --: | --: |
| 100 | 8 | 114 / 84 | 1.31 / 1.02 | 1.9 / 1.5 |
| 200 | 8 | 110 / 83 | 1.93 / 1.26 | 3.1 / 2.0 |
| 400 | 8 | 110 / 84 | 3.21 / 1.70 | 5.7 / 3.3 |
| 800 | 8 | 116 / 88 | 5.96 / 2.69 | 11.5 / 6.7 |
| 1,600 | 8 | 120 / 87 | 12.1 / 5.1 | 23.3 / 16.4 |
| 1,600 | 12 | 135 / 87 | 10.5 / 5.1 | 18.4 / 16.4 |

| Large keyframes | Baseline workers | CPU per copy, µs | Keyframe p50, ms | Keyframe p99, ms | Other p50, ms | Other p99, ms |
| --: | --: | --: | --: | --: | --: | --: |
| 100 | 8 | 114 / 86 | 5.0 / 3.6 | 7.8 / 5.8 | 1.18 / 0.84 | 1.8 / 1.3 |
| 400 | 8 | 112 / 88 | 17.0 / 8.4 | 27.3 / 14.4 | 2.95 / 1.29 | 5.1 / 2.6 |
| 1,600 | 8 | 117 / 86 | 84.9 / 33.6 | 164 / 104 | 12.1 / 4.1 | 77.6 / 29.9 |
| 1,600 | 12 | 134 / 86 | 68.2 / 33.6 | 96.5 / 104 | 10.2 / 4.1 | 40.4 / 29.9 |

- **These replace the comparisons above.** Stage 2 uses 21–28% less CPU per copy than
  the baseline at 8 workers, and 36% less than at 12.
- **Its median lead grows with the subscribers**: 22% at 100 to 58% at 1,600 with equal
  objects, and 27% to 60% for keyframes.
- **Its tail lead does not.** Against 12 workers at 1,600, p99 is 11% lower with equal
  objects, and for keyframes it is no better (96–109 ms against 95–98). Packets the
  subscriber host drops may be part of that: a larger ring gave 71–73 ms before, without
  the receive thread. They were not counted here.
- **The thread helps the baseline and costs Stage 2 something.** At 400 the baseline's
  keyframe p50 fell from 23.9 to 17.0 ms. Stage 2 with equal objects at 1,600 went from
  76 to 87 µs per copy and from 11.7 to 16.4 ms at p99, on different days' runs.
  "Tuning the receive side" below confirms it side by side.
- **Stage 3 is still not worth building.** Grants would shorten each send call by about
  a quarter, which more pool threads also do, and the tail they would have to improve
  is not set by the send calls alone.

**Tuning the receive side** (2026-12-23, artifacts `e2e-tune-2026-12-23-bf3-*`, scripts
and throwaway Quinn patches in `e2e-tune-2026-12-23-setup`). 1,600 subscribers, same
settings as above. Averages of two runs unless noted; "turn" is how long Quinn's
receive task may run before yielding, 50 µs by default (`RECV_TIME_BOUND`):

| Stage 2 | CPU per copy, µs | p99, equal objects, ms | Keyframe p50, ms | Keyframe p99, ms |
| --- | --: | --: | --: | --: |
| Task on the runtime, 50 µs turns (before the thread) | 76 / 78 | 12.8 | 39 | 98 |
| Receive thread | 85 / 87 | 16.5 | 37 | 93 |
| Receive thread, gathering for 100 µs after a wake | 85 / 87 | 17.5 | 58 | 96 |
| Receive thread, gathering for 1,000 µs | 83 / 86 | 18.9 | 70 | 118 |
| Task on the runtime, 500 µs turns | 79 / 80 | 12.6 | 32 | 73 |
| Task on the runtime, 2,000 µs turns | 83 / 86 | 13.9 | 34 | 101 |

CPU is equal objects / keyframes. The ordinary relay with 8 workers:

| Ordinary relay | CPU per copy, µs | p99, equal objects, ms | Keyframe p50, ms | Keyframe p99, ms | Packets dropped at its inbox, keyframes |
| --- | --: | --: | --: | --: | --: |
| Receive thread (three runs, above) | 120 / 117 | 23.3 | 85 | 164 | 0 |
| 500 µs turns (each run) | 117 / 117, 131 | 20.4 | 71, 82 | 180, 478 | 128,000, 104,000 |
| 2,000 µs turns (each run) | 116 / 118, 116 | 21.2 | 72, 71 | 90, 97 | 76,000, 77,000 |

- **The thread's cost to Stage 2 is real**: about 11% more CPU per copy, and with equal
  objects a p99 about 4 ms later.
- **It is not from sharing a core.** The thread shared its core in 3 of 61 samples.
  Keeping everything but the pool off the pool's cores left the CPU the same (one run).
  Pinning only the receive thread was refused on the card, so that was not tested.
- **It is not from waking often.** Gathering cut the thread's wakes to about a tenth;
  CPU barely moved and latency got worse. The cause is not known.
- **500 µs turns suit Stage 2.** They recover most of the CPU and all of the p99 for
  equal objects. The better keyframe tail here did not repeat ("The final comparison").
- **They do not suit the ordinary relay.** Its inbox overflows through the keyframe
  runs, and one run fell behind (97.7% delivered). 2,000 µs turns give it a better
  keyframe tail than the thread does, but it still drops packets. So the thread stays
  the default, and one turn length does not serve both relays.
- Only 1,600 subscribers were tried here, twice each.

**The final comparison** (2026-12-23, artifacts
`e2e-turn-2026-12-23-bf3-{fast8,w12}-{flat,kf}-s*-{1,2,3}-notrace`, scripts in
`e2e-turn-2026-12-23-setup`). Quinn `4cf3f68e` adds `QUINN_DPDK_RECEIVE_TURN_US`; Stage
2's profile sets it to 500, and the baseline keeps the receive thread, so each relay
receives the way that suits it. Three runs each of Stage 2 and of the baseline with 12
workers; the 8-worker baseline is from "With the receive thread", since nothing it runs
changed. The 12-worker baseline came out within 3% of its medians there. Medians,
baseline / Stage 2:

| Equal objects, 16 KiB | Baseline workers | CPU per copy, µs | p50, ms | p99, ms |
| --: | --: | --: | --: | --: |
| 100 | 8 | 114 / 83 | 1.31 / 1.00 | 1.9 / 1.7 |
| 200 | 8 | 110 / 80 | 1.93 / 1.26 | 3.1 / 2.0 |
| 400 | 8 | 110 / 80 | 3.21 / 1.70 | 5.7 / 3.2 |
| 800 | 8 | 116 / 82 | 5.96 / 2.69 | 11.5 / 6.1 |
| 1,600 | 8 | 120 / 79 | 12.1 / 4.7 | 23.3 / 12.1 |
| 1,600 | 12 | 134 / 79 | 10.5 / 4.7 | 18.4 / 12.1 |

| Large keyframes | Baseline workers | CPU per copy, µs | Keyframe p50, ms | Keyframe p99, ms | Other p50, ms | Other p99, ms |
| --: | --: | --: | --: | --: | --: | --: |
| 100 | 8 | 114 / 83 | 5.0 / 3.7 | 7.8 / 6.0 | 1.18 / 0.84 | 1.8 / 1.3 |
| 400 | 8 | 112 / 82 | 17.0 / 8.7 | 27.3 / 14.7 | 2.95 / 1.31 | 5.1 / 2.5 |
| 1,600 | 8 | 117 / 82 | 84.9 / 34.1 | 164 / 102 | 12.1 / 4.1 | 77.6 / 32.8 |
| 1,600 | 12 | 133 / 82 | 68.2 / 34.1 | 94.4 / 102 | 10.2 / 4.1 | 39.8 / 32.8 |

- **What the turns gained over the thread**: 1–9% less CPU per copy, most at 1,600, and
  at 1,600 with equal objects a p99 of 12.1 ms instead of 16.4. Below that, latency is
  the same.
- **The keyframe tail at 1,600 did not improve.** The 73 ms measured while tuning was two
  runs, 66 and 81 ms; these three gave 93, 102 and 102, the same as with the thread.
  The baseline with 12 workers gave 93, 94 and 99. So Stage 2 has no lead there.
- **Stage 2 drops packets while 1,600 subscribers join**: 0–540 with equal objects and
  400–10,600 with keyframes, all within the first seconds and none in the measured
  window. With the thread there were none.
- One of its keyframe runs at 1,600 delivered 99.65% of the copies due, and another had
  a p99.9 of 258 ms against 73 and 80 in the others. Neither was looked into.

## Effort

| To reach | Stages | Working days |
| --- | --- | --: |
| First relay number, go or stop | 0–2 | 11–16 |
| Grants working | 0–3 | 16–26 |
| Results fit for a paper | 0–4 | 21–31 or more |

## Not in this plan

- The DPA as the sender. It is slower than the Arm cores on this card.
- Handling clean acknowledgements on the fast path, and ordering copies across
  connections. Both follow from grants and wait for Stage 3.
- Running the slow path on the x86 host.

## Risks

- **Stage 2 is the software plan's step 4 on dedicated cores.** If it passes,
  the result so far is a software optimisation. The research claim rests on
  Stage 3 adding something measurable.
- **Lost wakeups and double writes.** Handing a subscriber between `run_group`
  and the table is the likeliest source of bugs; loom is the guard.
- **Upstream distance.** Stage 2 replaces moq-dev's session-scoped publishing
  for live subscribers and stays in the fork.
- **Fixed cores.** Fast cores that poll burn power when idle and are wasted
  when load shifts to acknowledgements.
- **The estimates.** They combine a relay profile without frame pointers with
  a single-threaded harness; Stage 0 and Stage 1 replace both.

## Where the changes go

- `deps/quinn`: checksum offload on `moq-trace/quinn-0.11`; `offload_build`
  and the stream call on `dpa-first-transmission`; the DOCA shim on
  `doca-sealer`, not merged: `engine` mode did not pass Stage 1.
- `deps/web-transport` and `relays/moq-dev-moq`: their own branches, following
  each repository's instructions.
- Workspace: the profile, then the pins once those commits exist.
