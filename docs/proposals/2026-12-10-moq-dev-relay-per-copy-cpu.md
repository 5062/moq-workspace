# Cutting moq-dev relay CPU per copy in software

Status: proposed plan. No code has changed. Every saving below is an estimate
from one profile and must be re-measured after each step.

## Objective

Lower the moq-dev relay's worker CPU per delivered copy on the BlueField-3 Arm
cores without hardware offload, keeping p99 forwarding latency equal or better.
The result also sets an honest software baseline for the
[BlueField-3 offload proposal](2026-11-29-quic-fanout-offload-bluefield3.md):
offload gains are measured against a relay that does not waste CPU.

## Evidence

The profile is `perf record -F 999 -g` of the untraced `moq-dev-moq-dpdk-bf3`
relay at 400 subscribers for 20 s, recorded 2026-12-02. It exists only as
`/var/tmp/moq-perf/perf.data` on winterfell01's BF3. The workload is 16 KiB
objects at 30 per second, 30 objects per group, over the IETF session path.
The relay binary had no frame pointers, so inclusive shares are approximate.

Worker threads used about 1.7 cores, about 140 µs per copy. The DPDK poller used
one more core, about a third of it in `clock_gettime`. Shares of worker CPU:

| Bucket | Share | Main code |
|---|--:|---|
| MoQ layer | ~35% | `moq_net::ietf` session driver and publisher |
| Packet building and sent-packet tracking | ~15% | `quinn_proto` `poll_transmit` without crypto |
| Software UDP checksum | ~13% | `write()` in `deps/quinn/quinn/src/runtime/dpdk.rs` |
| AES-GCM seal and header protection | ~10% | aws-lc via rustls |
| ACK and receive processing | ~9% | `handle_event`, `on_ack_received` |
| Rest of the DPDK transmit path | ~5% | mbuf alloc, mlx5 send |

Within the MoQ layer:

- **Re-polling idle branches: ~10–13% of worker CPU.** `ietf::session::start`
  polls six sub-futures in one `kio::wait` with one shared waker: the control
  stream reader (`adapter.run`), the accept-uni loop (`run_unis`), the accept-bi
  dispatch loop (`run_dispatch`), the `TaskSet`, and the two namespace loops.
  `DriverState::poll` also polls the bandwidth sampler. Any wakeup re-polls all
  of them. Several take quinn's connection lock only to return `Pending`:
  `poll_accept_uni` 1.5%, `poll_accept_bi` 1.2%, control-stream reads about
  3–4%, and `SendBandwidth::poll` 1.4% of all samples.
- **Serving the copy: ~16%.** `Publisher::run_group` reads frames, encodes the
  object header and length, and writes the payload. Header, length, and payload
  reach quinn as separate calls, each taking the connection lock and waking the
  connection driver.
- **Per-subscriber wakeups: ~5–8%.** Each object wakes every subscriber's session
  task separately through kio waiter lists and the tokio scheduler.
- **Instrumentation with nothing recording: ~3–4%.** These are the fork's
  `moq_trace` transport-call hooks and `tracing` spans.

## Plan

Each step lands alone and is measured the same way before the next starts:

- worker CPU per copy from the resource monitor at 400 and 800 subscribers;
- p99 forwarding latency;
- a fresh profile from the same `record.sh`.

### 0. Baseline

- [ ] Copy `/var/tmp/moq-perf/{perf.data,record.sh}` from the BF3 into
  `artifacts/phase0-bf3-perf-400`.
- [ ] Offload the UDP checksum to the NIC in the Quinn fork's DPDK socket. Set
  the mbuf TX checksum flags and write only the pseudo-header sum. Keep a valid
  checksum, since Linux GRO drops zero-checksum datagrams. This is about 13% of
  worker CPU.
- [ ] Build the profiled relay with frame pointers so call chains attribute
  correctly.
- [ ] Re-run the Phase 0 subscriber sweep and the profile. Every earlier DPDK
  number includes the software checksum.

### 1. Wake only the branch that has work

Estimated saving: 10–13%.

- [ ] Give each sub-future of the IETF session its own wakeup, so a new object
  no longer re-polls the accept loops, the control reader, and the bandwidth
  sampler. Options: poll the halves through `FuturesUnordered`, which tracks
  which child was woken, or move them into the existing `TaskSet`. An error
  from any half must still end the session.
- [ ] Check the lite session for the same pattern and fix it the same way.
- [ ] Run `just rs loom` and `just test` in moq-dev. The risk is a lost wakeup.

This changes no API or wire behavior, so it is a candidate for moq-dev upstream.

### 2. One quinn write per object

Estimated saving: 3–5%.

- [ ] In `run_group`, encode the object header and length into one buffer and
  pass header and payload to quinn together with `write_chunks`. That is one
  connection lock and one driver wakeup per copy instead of three or four.
- [ ] Keep `batched_and_streamed_frames_encode_identically` passing; it guards
  the wire format.

### 3. Free instrumentation when nothing records

Estimated saving: 3–4%.

- [ ] Make the fork's trace hooks and `tracing` spans skip their work when no
  session is recording. The provider contract does not change. Per AGENTS.md,
  the fork owns where its hooks go.

### 4. Fan out per object

Estimated saving: 5–10% beyond steps 1–3. This is the largest change and is
decided after step 3's profile.

- [ ] Prototype one loop per track that writes each new frame to every
  subscriber's open group stream directly. Fall back to the per-subscriber task
  only for a blocked stream, a filtered range, or a subscriber catching up.
- [ ] Shard subscribers across workers so the loop does not serialize every
  copy on one core and lengthen the tail.
- [ ] This replaces moq-dev's session-scoped publishing, so it is a maintainer
  decision upstream. Keep it in the fork until the numbers justify proposing it.

## Expected outcome

Steps 0–3 should remove roughly 30% of worker CPU with small, low-risk changes:
about 13% for the checksum and 15–20% for steps 1–3. Step 4 targets most of the
remaining wakeup and serving cost. Together they are comparable to or larger
than the roughly 30% ceiling for moving first transmission onto the DPA, and
they need no hardware.

## Where the changes go

- The checksum change belongs in `deps/quinn`, on its own branch.
- Steps 1–4 belong in `relays/moq-dev-moq`, on its own branch, following that
  repository's `CLAUDE.md` files.
- Update the workspace pins after those commits exist, and run `check-all` for
  the pin change.

## Risks

- **Estimates may not hold.** The shares come from one profile without frame
  pointers, so step 0's profile may move them.
- **Lost wakeups.** Steps 1 and 4 change wakeup structure; loom and the test
  suite are the guard.
- **Tail latency.** Step 4 trades per-subscriber parallelism for fewer wakeups.
  If p99 rises at equal load, shard finer or drop the step.
- **Upstream drift.** moq-dev's current upstream may already differ from the
  fork; check before preparing upstream patches.
