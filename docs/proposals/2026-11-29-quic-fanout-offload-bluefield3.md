# QUIC fan-out offload for MoQ relays on BlueField-3

Status: research proposal. Nothing here changes the event contract or a relay
profile yet.
As of 2026-12-23, no measurement supports using the DPA for this relay; see
[Merging acknowledgements](#merging-acknowledgements-2026-12-23).

## Objective

Find out whether a MoQ relay can move per-subscriber transmit work for live
objects from the BlueField-3 Arm cores to the datapath accelerator (DPA) and the
NIC's crypto engines, while QUIC connection state, congestion control, loss
recovery, and MoQ relay state stay in software. The hypothesis is that this
raises the number of subscribers one card serves at a fixed latency budget.
Success means more subscribers per Arm core at equal or lower p99 forwarding
latency, with ordinary QUIC clients on the other side.

## Why this is open

A relay receives each object once and sends one copy per subscriber. In the
[relay processing taxonomy](../relay-processing-taxonomy.md), phases 2–3 run
once per object and phases 4–6 run once per copy. Phase 6 is the most repetitive
part of a copy: build a short-header packet, write a STREAM frame, seal it with
the connection's AEAD key, apply header protection, and transmit. The payload
bytes are identical across copies; the keys, packet numbers, connection IDs,
stream IDs, and offsets are not.

Prior work stops short of this:

- [eXpressSFU](https://www.usenix.org/system/files/nsdi26-tran.pdf) (NSDI'26)
  is the closest design. It runs a WebRTC SFU's data plane on eight BlueField-2
  Arm cores with DPDK: decrypt SRTP, clone each packet, re-encrypt it per
  receiver with AES-GCM, and transmit. A "fast-control plane" on the card makes
  layer-switching decisions, and the bitrate controller, DTLS, and RTCP stay on
  the host behind a small key and stream-mapping API. It reports 8× lower packet
  latency at 150 users, 3× more concurrent users, and up to 60% less power. It
  does not use the DPA or BlueField-3. Its crypto runs in DPDK software on the
  Arm cores, because BlueField-2's mlx5 crypto driver lacks AES-GCM.
- [Scallop](https://www.cs.princeton.edu/~jrex/papers/sfu25.pdf) (SIGCOMM'25)
  replicates WebRTC media on a Tofino2 switch and on BlueField-3.
- Both are RTP/SRTP. Per-receiver re-encryption on a SmartNIC is therefore
  already done. What is open is QUIC on top of it: per-connection packet
  numbers and header protection, reliable stream framing, and in-flight state
  that the software ACK, loss-recovery, and congestion-control path must own.
  Neither uses the DPA.
- [IO-TCP](https://www.usenix.org/system/files/nsdi23-kim-taehyun.pdf)
  (NSDI'23) is the closest prior example of the proposed split. On BlueField-2,
  the host keeps all TCP control, including connection state, congestion and
  flow control, timers, and the decision to retransmit. The NIC's Arm cores run a
  stateless data plane. The host posts a "SEND" descriptor (connection tuple,
  sequence numbers, file ID, offset, length), and the NIC reads the file from
  NVMe by peer-to-peer DMA, splits it into packets, and transmits them.
  Retransmissions are just another SEND. TLS payload is sealed with ConnectX
  inline AES-GCM. Appendix A sketches "IO-QUIC", which has the NIC build QUIC
  headers and has the host map packet numbers to stream offsets. It is plaintext
  only. Three details carry over directly. An echo packet tells the host when
  data actually left, so RTT and retransmission timers start at send time. Host
  sends wait for earlier offloaded data to go out first, which keeps ordering
  intact. An "ACKD" command frees NIC-side payload buffers. This design needs the
  same three things: send timestamps in DPA completions, packet-number ordering
  between Quinn and the DPA, and a lifetime rule for the shared payload buffer.
  IO-TCP covers neither fan-out under per-connection keys, QUIC packet or header
  protection, nor the DPA.
- [Making QUIC Quicker with NIC Offload](https://portal.fis.tum.de/en/publications/making-quic-quicker-with-nic-offload/)
  (EPIQ'20) profiles QUIC stacks and proposes an offload architecture, without a
  programmable-NIC implementation.
- [The BlueField-3 DPA characterization](https://arxiv.org/html/2402.03041v4)
  (ICNP'24) finds the DPA weak per thread, closest to the wire, and sharply
  sensitive to working sets that exceed its cache.
  [DPA-Store](https://www.usenix.org/system/files/osdi26-schimmelpfennig.pdf)
  (OSDI'26) shows a full system designed around those limits, bounded by
  DPA–host PCIe traffic.
- [PnO-TCP](https://arxiv.org/html/2503.22930v1) and
  [FlexiNS](https://arxiv.org/html/2504.18432v1) move TCP and RDMA-compatible
  stacks onto the card. Neither handles QUIC or media fan-out.

This workspace already runs the starting point: `profiles/moq-dev-moq-dpdk-bf3.toml`
runs the moq-dev relay on the BlueField-3 Arm cores with the Quinn fork's DPDK
socket. `profiles/moq-dev-moq-dpdk.toml` runs the same relay on the x86 host
behind that card.

## Proposed split

| Layer | Placement | Work |
| --- | --- | --- |
| MoQ relay state | Arm | Sessions, subscriptions, track/group/object model, priorities, delivery timeouts |
| QUIC slow path | Arm (Quinn) | Handshake, key updates, ACK processing, loss detection, retransmission, congestion and flow control, stream state |
| QUIC first transmission | DPA plus crypto engine | Build packets from a fan-out descriptor, encrypt, apply header protection, transmit |

For each live object, the Arm side writes the payload once into memory the DPA
can reach. It then posts one fan-out descriptor listing, per selected copy: the
connection's 1-RTT keys, a packet-number range allocated in advance, the
destination connection ID, the stream ID and offset, and the precomputed MoQ
subgroup/object header bytes. The DPA builds and sends those packets and returns
completions mapping each packet number to the stream bytes it carried. Quinn
records those as in-flight data, so ACKs, loss detection, and retransmission run
unchanged in software.

Constraints the design must respect:

- **Congestion control stays authoritative.** The Arm side posts a copy only
  within that connection's congestion and flow-control credit. The DPA never
  sends beyond what it was granted.
- **Packet numbers stay monotonic per connection.** Ranges are allocated before
  posting. Any unused remainder is reported back and either skipped (QUIC allows
  gaps) or reclaimed.
- **Coverage is deliberately narrow.** Offload covers only first transmissions
  of 1-RTT STREAM data for live objects. Retransmissions, control frames,
  datagrams, ACKs, key updates, path migration, and coalesced long-header
  packets stay in software.
- **Per-connection state must fit the DPA cache.** The hot state per copy is keys,
  header-protection key, connection ID, and a packet-number cursor. How many
  connections fit before performance falls off is a headline result in its own
  right.

### Crypto placement is the main unknown

I found no NVIDIA documentation of QUIC-aware inline crypto on BlueField-3. The
documented AES-GCM paths are IPsec inline offload and the memory-to-memory (MMO)
engine, available through DPDK's
[mlx5 crypto driver](https://doc.dpdk.org/guides/cryptodevs/mlx5.html) with
BlueField-3 firmware 32.38.1002 or later. QUIC needs AES-128-GCM packet
protection plus one AES-ECB block per packet for header protection. Three
placements to compare:

1. **Software AES on DPA threads.** This is the most flexible option, but the DPA
   is weak per thread and may lack AES instructions.
2. **The MMO GCM engine, driven from the DPA or Arm.** This is hardware
   throughput, but it is not inline, and it has no header protection. Only the
   Arm can drive it; see the finding below. eXpressSFU (Appendix B) judged the
   [DOCA AES-GCM](https://docs.nvidia.com/doca/sdk/doca+aes-gcm/index.html)
   path ill-suited to media. Each request copies the mbuf into DOCA buffers,
   submits, polls, and copies the result back, and that overhead "often
   dominat[es]" the AES-GCM time. They give no numbers. Fan-out may change that
   tradeoff: the plaintext could be copied in once and sealed N times under
   different keys, which the microbenchmarks must test.
3. **Arm-side crypto with ARMv8 crypto extensions; the DPA only replicates and
   transmits.** This is the smallest change, and it gives the lower bound on the
   benefit.

**Finding (2026-12-10): the DPA cannot drive the GCM engine through any
supported API.** This rules out the DPA half of option 2. Checked against DOCA
3.4 on the BF3, with the 3.6.1 docs as well:

- The DOCA AES-GCM docs say "DOCA AES-GCM only supports datapath on the CPU".
  Tasks go through the Arm or host progress engine.
- The DOCA DPA device API (`doca_dpa_dev*.h`) offers RDMA verbs, memcpy, sync
  events, and comch. Its Ethernet SQs accept only `SEND`. It has no AES, GCM,
  DEK, or MMO operations.
- FlexIO's device WQE helpers cover Ethernet, RC, and UD sends, RDMA, atomics,
  LSO, local DMA, transpose, wait-on-data, and NOP. None is crypto.
- DPDK's mlx5 GCM path needs a QP created with the `mmo` (`crypto_mmo_qp`) bit.
  It posts crypto MMO WQEs that name a DEK object, plus a UMR QP that releases
  them. `struct flexio_qp_attr` has no `mmo` field, so a DPA-owned queue cannot
  be made into a crypto QP.
- The mlx5 crypto driver supports only AEAD AES-GCM, with no ECB or single-block
  path. Header protection is therefore software in every placement.

One untested, undocumented route remains: hand-write a crypto MMO WQE on a
FlexIO non-wire SQ, which already runs local-DMA WQEs, against a DEK created by
the host. It depends on firmware accepting crypto MMO on an SQ and on the DEK
being usable from the DPA's context.

**The inline engines cannot seal QUIC either.** IO-TCP drives ConnectX inline
TLS from a modified DPDK mlx5 driver, which is the same mechanism as Linux's
mlx5 kTLS TX (`en_accel/ktls_tx.c`). Per connection, the driver creates a DEK
and a TIS with TLS enabled, then posts static-params and progress-params WQEs.
Each send WQE carries that connection's TIS. Quinn's DPDK socket could do the
same. On the BF3, the SF ports report `tls-hw-tx-offload: on` and
`macsec-hw-offload: on`, and the uplinks report inline ESP. None of these
produces QUIC packets:

- The TLS engine finds records by following TCP sequence numbers. QUIC runs on
  UDP. Whether the hardware accepts a UDP packet tagged with a TLS TIS is
  untested.
- It authenticates the 5-byte TLS record header and leaves it on the wire. QUIC
  authenticates its own packet header.
- Its nonce is IV XOR record number, the same shape as QUIC's IV XOR packet
  number. But the engine's counter increments per record, while a connection's
  packet numbers skip whenever software sends packets. Every gap would need a
  resync.
- QUIC authenticates the header before header protection, but the wire
  carries the protected header. Any inline engine that takes its AAD from
  packet bytes authenticates the wrong bytes unless it understands QUIC.

ESP and MACsec authenticate their own headers and fail the same way.

**Header protection is cheap in software.** GCM is counter mode, so the 16-byte
sample is plaintext XOR keystream. Software can compute it without the
engine's output: 1–2 AES blocks of keystream, plus one AES-ECB block for the
mask, about 3 AES blocks per packet. The look-aside engine plus software header
protection is therefore a complete QUIC sealing path from the Arm.

Without the raw-WQE route, no supported placement keeps the Arm off every packet of
every copy:

- Option 2 on the Arm saves about 12 µs of the roughly 170 µs per copy (about
  7%). It also needs a plaintext copy per connection, because sealing a shared
  source fails.
- Option 3 leaves the DPA only copying (`doca_dpa_dev_post_memcpy`) and
  transmitting buffers the Arm has already sealed. That is close to the
  existing DPDK socket.
- Option 1 is the only route that takes both sealing and transmission off the
  Arm, and it is the weakest of the three.

Phase 1 decides between them. If none sustains line rate at the target fan-out,
the result is still publishable as a negative characterization. The project can
then pivot to deadline-aware dropping at the NIC, where crypto stays in software.

## Plan

### 0. Baseline and go/no-go

- [x] Sweep subscriber count and payload size on `moq-dev-moq`,
  `moq-dev-moq-dpdk`, and `moq-dev-moq-dpdk-bf3`.
  [experiments/phase0-sweep.sh](../../experiments/phase0-sweep.sh) runs it.
- [ ] Object rate and a video-like workload with periodic large keyframe
  objects. The runner sweeps neither.
- [x] Attribute per-copy time to taxonomy phases 4–6. Split phase 6 into
  packetization, AEAD, header protection, and socket transmit. Use the
  [CPU accounting](2026-10-04-cross-implementation-moq-cpu-accounting.md)
  metrics if they have landed, and elapsed intervals labelled as such if not.
- [ ] Sampling profile of the untraced relay to attribute real CPU.
- [ ] Gate: proceed only if phase 6 crypto and packetization account for a
  dominant, growing share of per-copy cost on the Arm cores. Record the share
  and the subscriber count at which the Arm cores saturate.

#### Phase 0 results (2026-11-29)

Workload: moq-dev relay with the Quinn fork, 16 KiB objects at 30 fps, 30
objects per group, a 20 s window. The publisher was on stark01 and the
subscribers on winterfell02. The BF3 runs used workspace commit `f5f8847` and
the x86 runs `ecd43c7`; both have the same relay and submodule pins. Artifacts
are under `artifacts/phase0-*`. Traced figures are elapsed phase time per copy,
taken from each run's window totals divided by copies, not CPU.

| Relay | Subscribers | Encode + encrypt per copy | Share of traced TX work | p99 forwarding latency | CPU per copy, traced | CPU per copy, untraced |
| --- | --- | --- | --- | --- | --- | --- |
| BF3 Arm, DPDK | 1 | 51 µs | 56% | 0.42 ms | — | — |
| BF3 Arm, DPDK | 100 | 41 µs | 58% | 3.2 ms | 262 µs | 166 µs |
| BF3 Arm, DPDK | 200 | 42 µs | 58% | 6.4 ms | 262 µs | 168 µs |
| BF3 Arm, DPDK | 400 | 43 µs | 59% | 12.7 ms | 275 µs | 174 µs |
| BF3 Arm, DPDK | 800 | — | — | — | — | 187 µs |
| x86, DPDK | 400 | 43 µs | 59% | 11.4 ms | 249 µs | not run |
| x86, kernel UDP | 400 | 115 µs | 73% | 4.2 ms | 518 µs | not run |

"CPU per copy" is relay CPU excluding the 1.0-core DPDK poller, divided by
delivered copies per second.

- **Per-copy cost is flat in fan-out.** On the BF3, MoQ TX work is about 5 µs,
  frame encode about 19 µs, packet encrypt about 22 µs, and other TX packet
  time about 25 µs. ACK processing from subscribers adds about 18 µs per copy
  at 200 subscribers.
- **Encryption cost is per packet.** Encrypt takes about 1.5 µs per full
  packet at 16 KiB and 64 KiB objects (15 and 57 packets per copy), and
  2.9 µs for the single packet of a 1 KiB object, so it scales with payload
  size.
- **The kernel relay's tail is shorter despite higher CPU.** It spread 6.2
  cores of work at 400 subscribers, while the DPDK profiles run 8 tokio
  workers.
- **Tail latency is the fan-out cost.** p99 forwarding latency grows about
  32 µs per subscriber, which matches one object's copies queueing across the
  8 workers: 400 × 170 µs / 8 ≈ 8.5 ms. Cutting per-copy CPU shortens the tail
  directly.
- **The Arm cores did not saturate.** At 800 subscribers the relay used
  4.5 worker cores and delivered every copy.
- **Tracing inflates CPU by about 55%** (262 versus 168 µs per copy), and the
  traced phases attribute only about 91 µs of the traced 262. The traced
  encode-plus-encrypt share is therefore not a share of real CPU. Even if all
  42 µs were real work, it would be at most about 25% of untraced per-copy CPU.
- **Placement matters less than expected.** On identical traced workloads, x86
  DPDK costs about the same per copy as the BF3 Arm cores. The kernel UDP
  socket costs 1.6–2× more than DPDK and grows with load.

Verdict: **conditional go.** Encode and encrypt are the largest identified
per-copy cost, and per-copy cost sets the tail latency. They are not shown to
dominate real CPU, because about half of untraced per-copy CPU is unattributed.
Before Phase 1, profile the untraced BF3 relay with sampling (`perf record` at
400 subscribers) to attribute that CPU, and settle the gate on that profile.

#### Merging acknowledgements (2026-12-23)

The DPA is slower than the Arm cores at sending on this card
([Arm fast-path plan](2026-12-21-arm-fast-path-fanout.md)), so its other
candidate job was the receive side: merging subscribers' acknowledgements before
they reach the relay. This test bounds what that could save, without DPA code. A
throwaway Quinn patch asked subscribers, through QUIC's ACK_FREQUENCY extension,
to acknowledge after about 1,000 packets or 25 ms instead of at their default.

Both relays are the same binary on the BF3, untraced: the
[fast path](../arm-fast-path-results.md) and the ordinary relay with 8 workers.
Equal objects are 16 KiB at 30 fps. The keyframe load sends 12,603-byte objects
with a 126,030-byte keyframe. Each cell gives two runs of 20 s. Packets are
counted at the subscriber host's NIC and include everything subscribers send.
CPU excludes the DPDK poller.

| Relay, load, subscribers | Acknowledgements | Packets from subscribers per copy | CPU per copy | p50 | p99 |
| --- | --- | --- | --- | --- | --- |
| Fast path, equal, 400 | default | 1.40, 1.40 | 79.9, 78.9 µs | 1.69, 1.72 ms | 3.1, 3.2 ms |
| | fewest | 1.09, 1.08 | 79.1, 78.3 µs | 1.59, 1.62 ms | 3.4, 3.1 ms |
| Fast path, equal, 1,600 | default | 1.34, 1.34 | 80.4, 79.0 µs | 4.72, 4.65 ms | 12.6, 12.2 ms |
| | fewest | 1.06, 1.07 | 80.9, 81.0 µs | 4.59, 4.52 ms | 11.3, 11.4 ms |
| Fast path, keyframes, 1,600 | default | 1.34, 1.30 | 81.8, 80.3 µs | 4.16, 4.10 ms | 50.9, 45.6 ms |
| | fewest | 1.03, 1.04 | 81.7, 80.6 µs | 3.93, 3.83 ms | 65.0, 45.1 ms |
| Ordinary, equal, 1,600 | default | 1.32, 1.32 | 118.8, 119.2 µs | 11.93, 11.93 ms | 23.1, 23.1 ms |
| | fewest | 0.90, 0.91 | 119.8, 121.8 µs | 13.24, 13.24 ms | 26.2, 27.5 ms |

- **There is little to merge.** Subscribers already send only about 1.3 packets
  per copy of about 16 packets. An intermediate setting, one acknowledgement per
  10 packets or so, did not lower that on the fast path.
- **Fewer acknowledgements saved no measurable CPU.** The fast path received
  about 20% fewer packets and the ordinary relay about 30% fewer. CPU per copy
  moved by no more than about 2%, and not consistently down.
- **The ordinary relay got worse.** Its p50 and p99 rose, and it delivered 99.6%
  and 99.0% of copies instead of all of them.
- **The fast path's tail may improve.** With equal objects at 1,600, p99 fell
  about 8%. Keyframe objects' own p99 fell from 108 and 100 ms to 93 and 86 ms,
  and the relay's receive queue dropped nothing, against about 10,000 packets
  before. The keyframe load's p99 over all objects did not improve. Two runs each
  make this a lead, not a result.

This does not measure what acknowledgements cost in total. Phase 0's 18 µs per
copy is traced elapsed time on an older relay, and the change here is too small
to derive a cost per acknowledgement. Work that follows the number of packets
acknowledged would also remain after merging.

Verdict: **do not build acknowledgement merging**, on the DPA or on the polling
core. With sending also slower there, no measurement so far supports using the
DPA for this relay.

Runs are under `artifacts/e2e-ack-2026-12-23-bf3-*`; the patch, scripts, and
summary are in `artifacts/e2e-ack-2026-12-23-setup`.

### 1. Microbenchmarks on the card

- [ ] AES-128-GCM seal throughput and latency per DPA thread and at full thread
  count, for 1200–1500-byte packets. Start from
  [BenchBF3](https://github.com/RC4ML/BenchBF3).
- [ ] MMO GCM engine throughput and latency from the Arm cores and, if reachable,
  from the DPA. Break latency into copy-in, submit, completion, and copy-out.
  Test sealing one plaintext buffer under N keys, which is the fan-out case
  eXpressSFU did not measure. Check whether a single AES-ECB block for header
  protection is supported or must be done in software.
- [ ] Software AES-GCM on the Arm cores with ARMv8 crypto extensions, batched by
  fan-out as eXpressSFU does with DPDK. This is the per-copy cost the DPA must
  beat.
- [ ] DPA packet transmit rate from a shared payload buffer with per-packet
  headers. Measure throughput as connection state grows from fitting in cache
  to exceeding it.
- [ ] Confirm the DPA can be programmed in the card's current mode (DPU versus NIC
  mode, DOCA and FlexIO versions, firmware).

### 2. Prototype

- [ ] In the Quinn fork, add a transmit hook that turns eligible STREAM data into
  fan-out descriptors and accepts completions as sent packets. Keep this in
  `deps/quinn` on its own branch, with the relay change in `relays/moq-dev-moq`,
  per their repositories' rules.
- [ ] Write the DPA handler with FlexIO: descriptor ring in, packets out,
  completion ring back.
- [ ] Check interoperability against unmodified Quinn and QUICHE subscribers,
  including loss, reordering, and retransmission of offloaded data.

### 3. Tracing across processors

- [ ] Emit DPA-side per-descriptor timestamps and counters into a ring the Arm
  side reads, with an explicit translation from the DPA clock to the Arm
  monotonic clock and a measured error bound.
- [ ] Coordinate any new provider events with `moq-trace/` and the workspace
  reader in one contract change. Reject captures from older schema versions.

### 4. Evaluation

- [ ] Maximum subscribers per Arm core at a fixed p99 forwarding-latency target,
  against the three baselines.
- [ ] Latency distributions per object and per copy, Arm CPU per object, and DPA
  thread utilization.
- [ ] Sensitivity to loss rate, which pushes more work back to the software slow
  path; to fan-out skew across tracks; and to keyframe bursts.
- [ ] A comparison with eXpressSFU's and Scallop's RTP numbers that quantifies
  what QUIC's per-connection crypto, framing, and reliability cost on the card.
- [ ] Power draw, which eXpressSFU reports, at equal subscriber load.
- [ ] Keep the host-versus-card comparison within one implementation. The
  existing `moq-dev-moq-dpdk` and `moq-dev-moq-dpdk-bf3` profiles do this.
  eXpressSFU's per-operation table compares Jitsi's host software stack with a
  DPDK reimplementation on the Arm cores, so its host-to-Arm speedups do not
  carry over to this baseline.

## Risks

- **Weak DPA.** The DPA may be too weak for software AES, and the MMO engine may
  be too slow per packet. Phase 1 settles this before any prototype work.
- **Quinn's internals.** Packet-number spaces, pacing, and packet coalescing may
  resist a clean split. Fall back to sending one STREAM frame per packet for
  offloaded data.
- **Pacing.** Moving transmission onto the DPA changes when packets leave.
  Offloaded sends must respect Quinn's pacer, or the evaluation must state that
  pacing moved to the card.
- **Payload encryption.** End-to-end MoQ payload encryption, where used, does not
  change the design. The relay still forwards opaque payload bytes and only
  re-protects the QUIC layer.

## Non-goals

This work does not offload the QUIC handshake, loss recovery, congestion-control
algorithms, or MoQ control messages. It does not modify subscribers, and it does
not target relays other than moq-dev for the prototype. Other relays stay as
baselines through their existing profiles.
