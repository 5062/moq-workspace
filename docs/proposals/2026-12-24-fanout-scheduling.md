# Scheduling fan-out by each subscriber's link

Status: stage 1's gate passed on the BlueField-3 testbed on 2026-12-25. The
packets it lost at the subscribers' network card came from a bug in the pool's send path,
which is fixed there. Stage 2's gate passed on the runs made there. Stage 3 is next. The
only relay change so far asks subscribers to acknowledge less often. The latencies under
"What the simulation says" rank send orders; they are not measurements of the relay.

## Objective

Find out whether a relay delivers live objects sooner by choosing whose packets to
seal and send next, instead of making each packet cheaper. The research question is
whether an order that follows each subscriber's link beats the order an SFU uses,
which sends every arriving packet to every subscriber in turn.

This needs the Arm fast path, which is finished on `claude/sweet-knuth-9038df` and not
merged. Its results are in `docs/arm-fast-path-results.md` on that branch. "The pool"
below is that relay, and "the ordinary relay" is moq-dev without it.

## Why the order might matter

- **Latency is waiting, not work.** At 1,600 subscribers a pool thread has 200 keyframe
  copies of 0.22 ms each, so its last copy leaves 44 ms after its first. The relay then
  uses 3.8 of the card's 16 cores on average, without the polling core.
- **The pool waits for the whole object.** A 126 KB keyframe takes 40 ms to arrive over
  a 25 Mbps uplink. The ordinary relay already forwards objects in parts.
- **The pool sends a copy faster than a link can take it.** The same keyframe takes 101 ms
  to drain at 10 Mbps, but its last packet was sealed in the first 0.22 ms. Meanwhile a
  subscriber on a fast link waits. The pool's packets are also not paced
  (`offload_build`'s `shortcut` comment), so all 106 land in the link's queue at once.
- **No run so far could show this.** Every measurement used unshaped 100 Gbit/s links.

## What the simulation says

`experiments/fanout-order-sim.py`, one keyframe, 1,600 subscribers, a 25 Mbps uplink, and
send costs fitted to the measured calls. Keyframe p50 / p99 in ms:

| Order | All 25 Mbps | All 100 Mbps | Mixed: the 10 Mbps half | Mixed: the 100 Mbps half | Longest link queue, mixed |
| --- | --: | --: | --: | --: | --: |
| Whole object, copy by copy (the pool) | 103 / 125 | 73 / 94 | 164 / 186 | 73 / 94 | 106 packets |
| Early, SFU order | 60 / 64 | 58 / 59 | 111 / 115 | 58 / 59 | 59 packets |
| Early, link order | 60 / 64 | 58 / 59 | 111 / 115 | 45 / 46 | 20 packets |

- **Most of the gain is starting early, which is not new.** It halves the p99, and SFUs
  and the ordinary relay do it already.
- **With equal links, link order gains nothing over SFU order.** The claim rests on
  mixed links. There the fast half's p99 falls 22%, the slow half's does not move, and
  link queues are a third as long.
- **22% is close to a ceiling.** The simulation knows every link's rate and has no loss,
  round trip, or congestion window.
- Sending 15 packets a call instead of 106 costs 21% more CPU per keyframe copy.

## Plan

Each stage ends at a gate. Stop at the first that fails and go to "If it fails".

### 0. Base

- [x] Branch from `claude/sweet-knuth-9038df`: `claude/fanout-scheduling`.
- [ ] Agree a slot on the BlueField-3 with any other session using it.

### 1. A testbed with real links

- [x] **Shape the subscribers' links**: `experiments/shape-links.sh`, run with sudo on
  winterfell01. It gives each subscriber's UDP port its own rate and 100-packet queue,
  even and odd ports apart, and matches only UDP from the relay to ports 20480-22527. It
  removes everything when its input ends, so a lost connection cleans up too.
- [x] Turn off receive offload on the interface meanwhile. It joins a burst into one
  packet, which a link would then pass whole.
- [x] Give the subscribers consecutive ports: `--subscriber-port 20480`.
- [x] **Shape the publisher's uplink in the bench**: `--uplink-mbps`. An object's latency
  counts from when it was due, so it includes the wait behind a keyframe.
- [x] **Report latency by link class.** `monitoring-summary.json` splits it into the even
  and the odd subscribers.
- [x] Check the shaper by itself: `experiments/shape-links-test.sh` sends 1,600 bursts of 40
  packets to links of 1 and 2 Mbps. Each takes within 5% of the time its link needs.
- [x] Check it with a relay, in a network namespace on the development machine: the
  ordinary relay with the kernel's socket, 20 subscribers, a 25 Mbps uplink, and 60
  keyframes per half. See the table below.
- [ ] Save the shaper's counters with each run's artifacts, in stage 3's runs.
- [x] Gate: with one subscriber and with 1,600, a keyframe drains within 5% of its link's
  rate, and a rate high enough not to matter leaves the unshaped p50 and p99 within the
  spread between runs. Both on winterfell01, with receive offload off in the unshaped runs
  too. See "The gate".
- [x] Find why the card drops packets on slow links; see "The card's drops".
- [x] Fix it in the Quinn fork, with a test: `f5df1347`.
- [x] Confirm on winterfell01 that the drops stop.

Keyframe p50 / p99 in ms from the check with a relay. 126,030 bytes take 40.3 ms at 25 Mbps
and, with packet headers, about 104 ms at 10 Mbps:

| Links | Even subscribers | Odd subscribers |
| --- | --: | --: |
| Not shaped | 41.4 / 41.9 | 41.4 / 41.9 |
| Even 10 Mbps, odd 100 Mbps | 110.1 / 111.1 | 41.4 / 41.9 |

The 10 Mbps links dropped 107 of 63,840 packets at a full queue.

#### The gate

On winterfell01 with the relay on the BlueField-3 and a 25 Mbps uplink. The rows with one
subscriber use the ordinary relay, the others the pool. "No limit" sends the packets
through the links without holding them to a rate.

| Subscribers, links | Runs | Keyframes a run | Keyframe p50, ms | Keyframe p99, ms |
| --- | --: | --: | --: | --: |
| 1, not shaped | 1 | 18 | 41.9 | 42.5 |
| 1, 10 Mbps | 2 | 18-19 | 108.0-110.1 | 109.1-112.2 |
| 1,600, not shaped | 2 | 118 | 68.2-69.2 | 94.4-95.4 |
| 1,600, no limit | 2 | 119 | 68.2-69.2 | 95.4-96.5 |

- **One subscriber:** the bytes on the link predict 108.8 ms for a keyframe.
- **1,600 links carry their rate.** Filled at 2 and 3 Mbps, the two halves carried 2.0 and
  3.0 Mbps a link on average, and no link can exceed its rate. Single links were not timed.
- **The links add at most a millisecond**, one step of the latency histogram.
- **Use runs of 120 seconds.** A 20-second window holds 19 keyframes, so one bad keyframe
  sets its p99: 93 to 116 ms without links and 117 to 161 ms with them. Taking each
  keyframe's own p99, the typical one is 93-94 ms in both.

Three faults had to be fixed first. One queue per half carried well under half the load,
so each half has 64. Without receive offload the card's 1,024-entry ring dropped up to
970,000 packets a run, so the shaper lengthens it to 8,192. `ifb` queues 32 packets by
default, which a keyframe's burst fills, so the links dropped 0.15% of packets at any rate
and the typical keyframe's p99 rose to 110-115 ms; the shaper lengthens that queue too.

#### The card's drops

With the pool and halves of 10 and 100 Mbps the card lost up to 6% of the packets, and none
with the ordinary relay or without a limit. **The pool floods one subscriber at a time with
empty packets.** `offload_build` (Quinn `bd5a01be`) builds packets while `has_unsent` says
the stream has data never sent, but `has_unsent` is also true while lost data waits to be
sent again, which `offload_build` leaves to the driver. So once a stream has lost data
queued, the pool's next write to it sends the new object and then STREAM frames without
data until the congestion window is full, tens of thousands or more. It takes loss, so it
needs links that drop, and the ordinary relay never calls `offload_build`.

- **On the testbed**, samples every 5 ms show all the drops in a few episodes, each under 140 ms.
  In each, one receive ring of 63 got 27,000 to 63,000 packets, 25 or more times a typical
  ring, and the card dropped another 130,000 to 770,000. The relay's card sent them: up to
  457,000 packets in 50 ms, of 121 bytes on average against about 1,200 otherwise. The extra
  packets on that ring are 73 to 87 bytes; an empty one is about 76.
- **In a simulation** of one connection at 4 Mbps, one `offload_build` call for a 12,603-byte
  object gave 36,161 datagrams: 9 with data and 36,152 of 33 to 35 bytes. Checking only for
  data never sent, as the fix does, brings the most datagrams at one instant from 49,613 to 428, against 89
  for the ordinary path, and Quinn's own tests still pass.
- **With the fix the drops stop.** Three runs on the same links, each sampled for 50 seconds,
  lost no packet at the card, against 3.1 million in the same run before it. No ring was
  flooded, and the relay's card sent at most 207,000 packets in 65 ms, full-sized ones.
- **It is not the relay's lost acknowledgements.** The relay drops packets at its inbox in
  these runs, but with a receive thread of its own it dropped none there and the card still
  lost 517,434.

Results of the pool on links that drop, before the fix, include this bug. With the
fix, the halves of 10 and 100 Mbps give the following. The ordinary relay's two runs were
20 seconds each, and disagree; the first came before the links' `ifb` queues were lengthened.

| Relay | Runs | Slow half, keyframe p50 / p99, ms | Fast half, keyframe p50 / p99, ms | Dropped at slow / fast links |
| --- | --: | --: | --: | --: |
| Pool | 3 | 229-231 / 302-348 | 123-128 / 231-245 | 1.7-1.8% / 1.1% |
| Ordinary, first | 1 | 157 / 298 | 129 / 241 | not recorded |
| Ordinary, second | 1 | 195 / 344 | 176 / 323 | 0.13% / 0.03% |

**Where the pool's delay on these links comes from.** Eighteen more runs on 2026-12-25, of 60
seconds, each changed one thing. A keyframe is about 100 packets, the pool sends it at once,
and a link queues 100. At 1,600 subscribers on halves of 10 and 100 Mbps unless a row says
otherwise, keyframe p50 / p99 in ms:

| Change | Runs | Slow half | Fast half | Dropped at slow / fast links |
| --- | --: | --: | --: | --: |
| None | 3 | 233-243 / 340-424 | 126-138 / 250-306 | 1.8-2.1% / 1.1-1.2% |
| Links queue 2,000 packets | 2 | 187-193 / 298-302 | 96-99 / 235 | none |
| The relay receives on a thread of its own | 2 | 212-218 / 344-419 | 140-145 / 315-356 | 0.3-0.4% / 0.2-0.3% |
| Both | 2 | 201 / 344-386 | 128 / 319-348 | none |
| Cubic instead of BBR | 2 | 201-203 / 315-340 | 118-122 / 250-277 | 0.6% / 0.6% |
| All links 100 Mbps | 1 | | 126 / 197 | 1.1% |
| All links 100 Mbps, queues of 2,000 | 1 | | 100 / 191 | none |
| 100 subscribers | 1 | 147 / 199 | 54 / 107 | 0.2% / 1.3% |
| 100 subscribers, queues of 2,000 | 1 | 147 / 149 | 53 / 55 | none |
| 400 subscribers, queues of 2,000 | 1 | 153 / 195 | 61 / 138 | none |
| No limit | 2 | 69-70 / 122-134 | 69-71 / 122-136 | none |

- **Bursts cost about 30 ms of the fast half's p50 and 50 ms of the slow half's**, and 15 to
  70 ms of the fast half's p99. With 100 subscribers they are the whole tail.
- **The packets the relay drops at its inbox are not a cause.** A receive thread empties the
  inbox and the fast half gets slower. The relay's card still drops 87,000 to 140,000 a run,
  whose cost is not known.
- **Most of the fast half's p99 comes with load.** With nothing dropped at the links it goes from
  55 ms at 100 subscribers to 138 at 400 and 235 at 1,600, though the link adds 10 ms to a
  keyframe. The slow half adds about 40 of that: with every link fast it is 191.
- **Acknowledgements look like that load.** On these links the relay receives about 255,000
  packets a second, against 91,000 without a limit for the same objects, and its Tokio
  workers use 3.8 cores instead of 1.8. The next runs test it.

An earlier version of this page said that the links' queue length changed nothing. That run was
faulty: setting the rates after the queue had put it back to 100 packets. The samples and
scripts of the eighteen runs are in `artifacts/links-delay-2026-12-25`.

**Acknowledgements are most of the pool's load delay.** A test patch, since made
the setting `--server-quic-ack-packets`, has the relay ask its subscribers, through QUIC's acknowledgement frequency extension, to acknowledge
once in 10 packets or 5 ms, or once in 40 or 10 ms. By default Quinn does so for every other
packet, or for each batch that it receives. Fifteen runs of 60 seconds with one binary, 1,600
subscribers, halves of 10 and 100 Mbps, keyframe p50 / p99 in ms:

| Relay | Links queue | Acknowledge once in | Runs | Slow half | Fast half | Relay receives, packets/s | Cores |
| --- | --: | --: | --: | --: | --: | --: | --: |
| Pool | 2,000 | default | 2 | 184-187 / 277-294 | 95-99 / 206-226 | 257,000 | 6.4-6.5 |
| Pool | 2,000 | 10 | 2 | 170 / 199-229 | 80-81 / 121-143 | 111,000 | 5.2 |
| Pool | 2,000 | 40 | 2 | 172 / 195 | 76-78 / 104-105 | 61,000 | 4.7 |
| Pool | 100 | default | 1 | 233 / 323 | 130 / 258 | 253,000 | 6.5 |
| Pool | 100 | 10 | 2 | 212 / 250-252 | 107-108 / 134-143 | 110,000 | 5.3 |
| Pool | 100 | 40 | 2 | 214 / 239-298 | 101 / 112-180 | 61,000 | 4.7-4.8 |
| Ordinary | 2,000 | default | 2 | 166-184 / 310-411 | 133-164 / 245-403 | 305,000 | 8.7 |
| Ordinary | 2,000 | 10 | 2 | 182-191 / 386-415 | 140-147 / 847-864 | 141,000 | 8.8 |

- With links that queue 2,000 packets, one in 40 leaves the fast half where the link alone
  would put it: 10 ms above the p50 without a limit.
- The relay's card and inbox also nearly stop dropping, from 515,000-599,000 packets a
  run to under 5,000. So these runs do not say whether handling the acknowledgements or
  losing them is what costs the time.
- **The ordinary relay gets worse**, 847 and 864 ms against 245 and 403. The cause is not
  known, so the request belongs to the pool only for now.
- It needs subscribers that support the extension. Loss other than at the links' queues was
  not tested. Samples, scripts, and the patch are in `artifacts/links-acks-2026-12-25`.

### 2. Is there room?

Yes. The 72 runs planned here, of the ordinary relay with 8 and 12 workers and the pool at
400 and 1,600 subscribers on four sets of links, were dropped on 2026-12-25: the runs on
mixed links above already settle the gate, by a wide margin.

- [x] Gate: on mixed links at 1,600 subscribers, the better relay's keyframe p99 for the
  fast half is at least 60 ms. It is 231-245 ms for the pool (three runs) and 241 and 323 ms
  for the ordinary relay with 8 workers (two runs). With 12 workers it was not run on
  mixed links; on links that are not shaped it is 106 ms (one run). The simulated link order
  gives 46.

This shows delay to remove, not that sending in another order removes it. Most of it goes
without one: when subscribers acknowledge once in 40 packets, the pool's p99 is 112 and 180 ms
in two runs. That still passes, by less, and is what an order has to beat.
Not measured: the ordinary relay at 400 subscribers, 1,600 all at 10 or 25 Mbps, and
retransmissions, which the relay does not count. The scripts for the full set are in
`artifacts/room-2026-12-25-setup`.

### 3. Start early

The pool learns to send a frame that is still arriving. This is the SFU-order relay that
stage 4 must beat, and worth keeping by itself.

- [x] First, a relay setting that asks subscribers to acknowledge less often, from the test
  patch above, so that the pool compared against has it: `--server-quic-ack-packets`, 40 in
  the pool's profile and off elsewhere.
- [ ] `model/group.rs`: `serve_parked` also reads the group's `partial` frame, up to
  `FrameBuf::written`. Writing part of a frame notifies the pool; at present only
  completed frames do.
- [ ] `fanout.rs` and `ietf/publisher.rs`: `Sink::write` takes a range of the frame, writes
  the object header once, and advances to the next object at the end of the frame.
- [ ] Send at most 15 packets a call, all sinks once before any sink again.
- [ ] A frame aborted halfway resets the streams that carry part of it, as `run_group` does.
- [ ] Unit tests beside the present `fan_out_*` ones: parts add up to the same bytes, a
  short write partway is finished by the publisher, and an abort partway resets.
- [ ] Gate: at 1,600 subscribers on 25 Mbps links, keyframe p99 is at least 30% below both
  the pool's and the ordinary relay's, and other objects' p99 is no worse. Measure all
  three in the same session, the pool with and without fewer acknowledgements.

### 4. Link order

- [ ] `quinn`: `write_chunks_now` also returns the connection's bytes in flight and the
  time its pacer allows the next send, both of which quinn-proto has.
- [ ] `fanout.rs`: each thread keeps its sinks across groups and tracks in one queue. It
  serves the sink with the least in flight, passes over one its pacer holds back, and
  sleeps until the earliest is due.
- [ ] Compare four orders in one binary, chosen by a setting: the pool's, SFU order, SFU
  order with pacing, and link order. Add a fifth that is told the true link rates, which
  separates a bad order from a bad estimate.
- [ ] Gate, on mixed links at 1,600 subscribers against **the better of the two SFU
  orders**: the fast half's keyframe p99 is at least 15% lower, the slow half's is at most
  5% higher, and CPU per copy is at most 5% higher. If only the order with true rates
  passes, the problem is estimating the link; try quinn's BBR before stopping.

### 5. What would make it a paper

Only after stage 4 passes, in this order:

- [ ] **Drop late instead of sealing late.** Past the load the pool can carry, skip a
  group that will miss its deadline before spending CPU on it. Sweep subscribers to
  overload and count objects delivered in time.
- [ ] **Loss** of 0.1%, 1%, and in bursts, and round trips of 20 and 80 ms.
- [ ] **Several tracks**, with keyframes that coincide and that do not.
- [ ] **The DPA as the release stage.** Arm cores seal 15 packets at a time and a DPA thread
  sends each when it is due, or discards it. A seal request plus a send costs a DPA thread
  about 1,400 cycles, 0.75 µs, once header protection is left out, so a few threads could
  carry 1,600 subscribers. Compare it with pacing on the Arm cores and with the NIC's own
  send scheduling, and keep it only if it beats both.
- [ ] The same relay on x86, to show what belongs to the card and what does not.

## If it fails

Write the measurement paper: what a DPU can and cannot offload from QUIC fan-out. The
results on the DPA, the crypto engine, grants, and merged acknowledgements exist. Stages
1 and 2 give it the shaped links it lacks. It would still need loss, a second relay, and
the pool on x86.

## Prior work to beat or cite

- [eXpressSFU](https://www.usenix.org/system/files/nsdi26-tran.pdf) (NSDI'26) forwards RTP
  packet by packet from SmartNIC cores: the SFU order.
- [LiveNet](https://dl.acm.org/doi/pdf/10.1145/3544216.3544236) (SIGCOMM'22) splits a live
  CDN node into a fast path that forwards packets and a slow path for recovery. Read it in
  full before stage 3; only its abstract and slides were checked.
- Pacing by itself is standard for QUIC (RFC 9002). The claim is the order in which a
  relay short of time serves many paced connections. A search on 2026-12-24 found no
  paper on that, but it was not exhaustive.

## Risks

- **The effect is small.** 22% in an ideal model can vanish in a real one. Stage 2 and the
  order with true rates are there to find out cheaply.
- **Bytes in flight mislead when round trips differ.** A distant fast link looks like a
  slow one. The 80 ms runs test it; subtracting rate times minimum round trip is the fix.
- **Congestion control may set the order by itself.** If windows already hold slow links
  back, SFU order with pacing equals link order and stage 4 fails.
- **Smaller calls cost CPU**, and at 1,600 subscribers they add 9 ms to a thread's round.
- **The shaped host is shared**, and shaping costs it CPU that could look like latency.
