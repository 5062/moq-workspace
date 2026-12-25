# Scheduling fan-out by each subscriber's link

Status: stage 1's gate passed on the BlueField-3 testbed on 2026-12-25. One fault of the
testbed, packets lost at the subscribers' network card, is open and comes before stage 2.
No relay code has changed. The latencies under "What the simulation says" rank
send orders; they are not measurements of the relay.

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
- [ ] Save the shaper's counters with each run's artifacts, in stage 2's sweep script.
- [x] Gate: with one subscriber and with 1,600, a keyframe drains within 5% of its link's
  rate, and a rate high enough not to matter leaves the unshaped p50 and p99 within the
  spread between runs. Both on winterfell01, with receive offload off in the unshaped runs
  too. See "The gate".
- [ ] Stop the card's drops on slow links; see "The gate".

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

**Open: the card still drops packets when the pool sends to slow links.** With 10 and 100
Mbps halves it lost 6% of the packets in one 10-second sample, before they reached a link.
No CPU spent more than a fifth of its time on receiving in the run where that was sampled.
It lost none with the ordinary relay on the same links, nor with the pool and no limit. The
cause is not known. Until it is fixed, the pool's results on slow links count losses that
the links did not cause.

### 2. Is there room?

No relay code. Three runs each of the ordinary relay with 8 and with 12 workers and the
pool, at 400 and 1,600 subscribers, on links of 10, 25, 100, and mixed 10 and 100 Mbps,
with keyframes: 72 runs. At 120 seconds of window each they take about three hours.

- [ ] Report keyframes and other objects apart, by link class, with CPU per copy, packets
  lost at the shaper, and retransmissions.
- [ ] Gate: on mixed links at 1,600 subscribers, the better relay's keyframe p99 for the
  fast half is at least 60 ms. The simulated link order gives 46, so less than that
  leaves too little to win.

### 3. Start early

The pool learns to send a frame that is still arriving. This is the SFU-order relay that
stage 4 must beat, and worth keeping by itself.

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
  the pool's and the ordinary relay's, and other objects' p99 is no worse.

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
