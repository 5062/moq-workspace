# Sending relay copies from dedicated Arm cores: results

2026-12-23. This summarizes the
[fast path plan](proposals/2026-12-21-arm-fast-path-fanout.md), which holds the full
record: every experiment, artifact name, and number that was later corrected.

## Summary

A relay sends one copy of each object to every subscriber. We moved that work in moq-dev
from its Tokio workers to eight threads pinned to their own Arm cores on a BlueField-3,
and compared it with the same relay without them, from 100 to 1,600 subscribers.

- **It costs less CPU**: 27–34% less per copy than the ordinary relay with 8 workers, and
  38–41% less than with the 12 that gave it its lowest latency at 1,600 subscribers.
- **It is faster for most objects, more so with more subscribers**: the median is 24%
  lower at 100 and 61% lower at 1,600 than with 8 workers. With large keyframes the
  median keyframe arrives in 25–60% less time.
- **The slowest 1% improve too, with one exception.** With equal-size objects p99 is
  35–48% lower from 200 subscribers up. The slowest keyframes at 1,600 subscribers are no
  faster than on the ordinary relay with 12 workers.
- **It is a software optimization.** The part that would have been new, permission to
  send granted ahead of each object, was measured first and not built: it could take at
  most a quarter off a send call.

## What was built

| Piece | Where | What it does |
| --- | --- | --- |
| Build and seal in one call | quinn, `offload_build` | Builds a stream's packets into the caller's buffer, 1.4 µs a packet against 2.1 for `poll_transmit` |
| Send from any thread | quinn, `SendStream::write_chunks_now` | Writes, builds, and sends an object on the calling thread's own NIC queue |
| Fan-out pool | moq-dev, `rs/moq-net/src/fanout.rs` | At the live edge a subscriber's stream is parked with its group; each pinned thread writes completed frames to its share |
| Receive thread or longer turns | quinn, `runtime/dpdk.rs` | Keeps acknowledgements from waiting behind other tasks |

A subscriber that falls behind goes back to the ordinary path until it catches up. The
pool forwards an object once it is complete, where the ordinary path streams it in parts.

`profiles/moq-dev-moq-dpdk-bf3-fast.toml` runs the relay with the pool, called Stage 2 in
the plan, and `profiles/moq-dev-moq-dpdk-bf3.toml` runs the ordinary one.

## How it was measured

- **Hosts.** The relay ran on winterfell02's BlueField-3 (16 Cortex-A78AE cores) over
  DPDK. The publisher and all subscribers ran on winterfell01, so latency uses one clock.
- **Workload.** One track at 30 objects a second in groups of 30. Either every object is
  16 KiB, or each group opens with a 126 KB keyframe followed by 29 objects of 12.6 KB,
  about the same bit rate.
- **Runs.** 15 s warm-up, 20 s measured, no tracing. Every figure is the median of three
  runs. All relays had the same improvements to the ordinary path.
- **Latency** is from the publisher's stamp to the subscriber having the whole object.
- **CPU per copy** is the relay's CPU over copies delivered. It leaves out the DPDK
  polling thread, which takes one full core on both relays whatever the load. Counting it,
  the saving is 7% at 100 subscribers, 16% at 400, and 29% at 1,600.
- **Each relay receives the way that suits it.** The ordinary relay needs a thread for
  it; the pool leaves the workers time to do it in turns of up to 500 µs. The ordinary
  relay drops packets that way, and the thread costs the fast path 1–9% more CPU.

## Results

Each cell is ordinary relay / fast path.

**Every object 16 KiB:**

| Subscribers | Ordinary workers | Relay cores | CPU per copy, µs | p50, ms | p99, ms | p99.9, ms |
| --: | --: | --: | --: | --: | --: | --: |
| 100 | 8 | 0.34 / 0.25 | 114 / 83 | 1.31 / 1.00 | 1.92 / 1.70 | 2.13 / 4.2 |
| 200 | 8 | 0.66 / 0.48 | 110 / 80 | 1.93 / 1.26 | 3.1 / 2.03 | 3.6 / 5.0 |
| 400 | 8 | 1.32 / 0.96 | 110 / 80 | 3.2 / 1.70 | 5.7 / 3.2 | 6.5 / 4.0 |
| 800 | 8 | 2.79 / 1.97 | 116 / 82 | 6.0 / 2.69 | 11.5 / 6.1 | 13.5 / 14.5 |
| 1,600 | 8 | 5.8 / 3.8 | 120 / 79 | 12.1 / 4.7 | 23.3 / 12.1 | 26.7 / 21.5 |
| 1,600 | 12 | 6.4 / 3.8 | 134 / 79 | 10.5 / 4.7 | 18.4 / 12.1 | 22.8 / 21.5 |

**A large keyframe opens each group:**

| Subscribers | Ordinary workers | CPU per copy, µs | Keyframe p50, ms | Keyframe p99, ms | Other objects p50, ms | Other objects p99, ms |
| --: | --: | --: | --: | --: | --: | --: |
| 100 | 8 | 114 / 83 | 5.0 / 3.7 | 7.8 / 6.0 | 1.18 / 0.84 | 1.80 / 1.34 |
| 400 | 8 | 112 / 82 | 17.0 / 8.7 | 27.3 / 14.7 | 2.95 / 1.31 | 5.1 / 2.49 |
| 1,600 | 8 | 117 / 82 | 84.9 / 34.1 | 164 / 102 | 12.1 / 4.1 | 77.6 / 32.8 |
| 1,600 | 12 | 133 / 82 | 68.2 / 34.1 | 94.4 / 102 | 10.2 / 4.1 | 39.8 / 32.8 |

- Every run delivered at least 99.65% of its copies. The only ones below 99.9% were
  keyframe runs at 1,600 subscribers, on both relays.
- p50 and p99 do not overlap between the two relays' runs, except the keyframe p99 at
  1,600 against 12 workers: 93–102 ms on the fast path, 93–99 on the ordinary relay.
- p99.9 with equal objects is not reliably better. It is lower at 400 and at 1,600
  against 8 workers, and within the spread between runs elsewhere.

## Why latency grows with subscribers

An object is due to every subscriber at once, so its last copy waits for all the others.
In the ordinary relay the workers send copies among all their other tasks. A pool thread
does nothing else and needs about 37 µs a copy, so the last of its 50 copies at 400
subscribers leaves about 2 ms after the object arrives.

A keyframe copy takes a pool thread 0.22 ms, and at 1,600 subscribers each thread has 200
of them: 50 ms of work. That sets most of the keyframe latency. Twelve pool threads
sent the median copy about 7 ms sooner, though the subscribers' own times hardly showed
it. Two other things add to it:

- **The publisher waits for acknowledgements** from the relay, and the keyframe reaches
  the relay up to 14 ms late. This was measured before the receive fixes below.
- **The subscriber host drops packets** in some keyframes. A receive ring of 8,192 entries
  instead of 1,024 stopped that and gave a keyframe p99 of 71–73 ms in two earlier runs.
  The results above use 1,024, so part of their slowest 1% may come from that host.

## Why grants were not built

The plan's next stage was to grant each subscriber's packet numbers, keys, and window
before the object arrives, so the pool could send without the connection's lock.

- **The lock is not a cost.** At most 0.6% of copies found it held, under every load tried.
- **Grants could move the bookkeeping, 22–25% of a send call**, off the critical path.
  That is about 0.45 ms for a thread's last copy at 400 subscribers, and an estimated 7 ms
  off the median keyframe at 1,600. The work would still be done, so CPU stays about the
  same.
- **More pool threads gain about as much at 1,600** with a setting.

The estimates come from timers in the send call; grants themselves were never run.

## What had to be fixed for a fair comparison

Each of these had made one relay look better or worse than it is:

| Problem | Effect | Fix |
| --- | --- | --- |
| DPDK's packet pool made every sending thread spin when one was preempted | Stalls of up to 77 ms on the fast path | A pool that tolerates preemption |
| The ordinary relay woke idle branches and wrote each object in pieces | 15% more CPU per copy, with a log filter | Fixed for both relays |
| The bench client stalled in its allocator and shared one runtime | Added about 10 ms to p99 at 1,600 | jemalloc and a runtime per CPU |
| One task receives for every connection and rarely got a turn | The ordinary relay collapsed at 1,600 | A receive thread, or longer turns |
| A 1 s warm-up measured the burst of joins | Inflated latency in the first 10–15 s | 15 s warm-up |

Earlier figures in the plan predate some of these fixes and should not be quoted. Two of
them are an ordinary relay that cannot serve 1,600 subscribers and a 73 ms keyframe p99
from two tuning runs, which three more did not repeat.

## After the comparison: an empty packet per copy

2026-12-24. A profile of the fast path's relay at 400 subscribers (`perf`, 15 s inside the
measured window, classified with `experiments/perf-classify.py`) split its 80 µs per copy
into 37 on the pool threads and 44 on the Tokio workers:

| Tokio workers' work | µs per copy |
| --- | --: |
| Acknowledgements and receive | 12.5 |
| Parking and waking workers, Tokio's scheduler, connection driver | 12.6 |
| Sending packets through `poll_transmit` | 10.5 |
| MoQ layer: per-subscriber wakeups, serving, re-polls | 4.6 |
| Timers, congestion and pacing checks | 3.1 |

- **Acknowledgement cost follows the packets acknowledged**, about 0.6 µs each: 9.3 of the
  12.5 µs release sent-packet records and stream ranges one packet at a time. Decrypting
  the ACK packets is about 2 µs.
- **The workers were sending an empty packet after every object.** A traced run at 100
  subscribers showed 1.22 packets of 30 bytes per copy from the workers, each 30–50 µs
  after the pool's burst. `write_offload_frame` took a stream's data and left the stream
  queued for `poll_transmit`, which started a packet, found nothing to write, and sent
  the header, padding, and tag.

quinn now takes the stream off the queue with the last of its data. At 400 subscribers
with 16 KiB objects, untraced:

| | Before, 3 runs on 23 Dec | Fixed, 2 runs on 24 Dec |
| --- | --- | --- |
| CPU per copy, µs | 79.0, 79.6, 80.4 | 67.7, 67.8 |
| Tokio workers | 43.1–44.1 | 31.7, 31.9 |
| Pool threads | 36.1–36.4 | 35.7, 36.0 |
| p50, ms | 1.69–1.70 | 1.75, 1.77 |
| p99, ms | 3.11–3.24 | 3.15, 3.28 |
| 30-byte packets from the workers, per copy, at 100 subscribers | 1.22 | 0.00 |
| Small packets received, per copy, at 100 subscribers | 1.43 | 1.12 |

- **CPU per copy falls 15%, all of it on the workers.** Latency does not improve; the
  median is 0.06 ms higher, and the runs were a day apart, so that may not be the fix.
- **A second profile of the fixed relay puts the workers at 31 µs per copy**: 11.3 for
  acknowledgements and receive, 10.4 for parking, waking and scheduling, 3.5 for the MoQ
  layer, 3.1 for sending through `poll_transmit` (10.5 before), and 2.0 for timers and
  congestion checks. The pool threads are unchanged at 36, of which 13.2 is sealing.
- **Releasing a write's acknowledged stream data in one step saves 2 µs more.** Inside
  ACK processing, 4.0 µs per copy released the stream's bytes packet by packet and 2.4
  removed sent-packet records. quinn now merges frames that continue one another before
  releasing them: 65.4, 65.6, 65.7 µs per copy in three runs, against 67.7 and 67.8, with
  latency unchanged. A single record for an object's packets was not built.
- **The tables above predate the fix**, and the fixed relay was measured only at 400
  subscribers with equal objects. The ordinary relay does not use this path.
- **Nothing left on the workers is work for the card.** What remains is releasing
  acknowledged packets and waking a task for each inbound packet. One sent-packet record
  per copy, and handling ACKs in batches off the connection tasks, were not tried.

The runs are `artifacts/perf-2026-12-23-bf3-fast8-s400-notrace`,
`artifacts/perf-2026-12-24-bf3-fast8-fix-s400-notrace`,
`artifacts/trace-2026-12-24-bf3-fast8-s100`, `artifacts/fix-2026-12-24-bf3-fast8-*`, and `artifacts/ackrun-2026-12-24-bf3-fast8-*`.

## Limits

- **Packet loss was not evaluated.** Loss moves copies back to the ordinary path, so the
  gain would probably shrink. Every result here is for a network without added loss.
- **One card, one publisher, one track, one subscriber host.** The pool on an x86 relay was
  not measured.
- **The ordinary relay's worker count was tuned only at 1,600.** Below that it ran with 8.
  In earlier rounds more workers lowered its latency slightly and cost more CPU.
- **The fast path has 16 sending threads**, 8 workers and 8 in the pool, on 15 cores, and
  that split was not tuned.
- **Joins are not covered.** While 1,600 subscribers join, the fast path drops up to
  10,600 incoming packets. It dropped none after that.
- **The two relays' runs were not all interleaved.** The 8-worker runs are from earlier the
  same day. The 12-worker runs alternated with the fast path's and matched their own
  earlier results within 3% on every figure in the tables but p99.9.
- **Not explained:** why receiving on a thread costs the fast path CPU, the copies missing
  from keyframe runs at 1,600, and one fast-path run there whose p99.9 was 258 ms against
  73 and 80 ms in the others.
- **It lives in forks** of quinn, web-transport, and moq-dev, behind moq-net's `trace`
  feature.

## Sealing on the crypto engine, and a packet cache

2026-12-26. A prototype seals the pool's packets on the BlueField-3's crypto engine
through DPDK, in the buffers they are sent from. It costs 7–10% less Arm CPU a copy than
software sealing, once each packet is flushed from the core's cache before it is posted.
Both have a packet-buffer cache for each sending thread, which saved software 8% first.

CPU per copy in µs, 16 KiB objects, untraced. 400 is the median of three interleaved
runs, 100 and 1,600 are two each:

| Subscribers | Sealing | Total | Pool threads | Tokio workers | p50, ms | p99, ms |
| --: | --- | --: | --: | --: | --: | --: |
| 100 | software | 67.5, 67.5 | 30.7, 30.7 | 36.8, 36.8 | 1.00, 1.02 | 1.44, 1.54 |
| 100 | engine, no flush | 66.8, 68.2 | 28.1, 28.8 | 38.8, 39.5 | 1.01, 1.02 | 1.46, 1.64 |
| 100 | engine | 61.1, 61.9 | 25.4, 25.4 | 35.6, 36.5 | 1.02, 1.02 | 1.46, 1.67 |
| 400 | software | 60.6 | 30.6 | 30.0 | 1.72 | 3.11 |
| 400 | software, flush | 63.8 | 35.0 | 28.9 | 1.75 | 3.05 |
| 400 | engine, no flush | 60.7 | 27.6 | 33.0 | 1.72 | 3.15 |
| 400 | engine | 54.5 | 24.5 | 30.0 | 1.70 | 3.57 |
| 1,600 | software | 60.9, 61.3 | 31.2, 31.3 | 29.6, 30.1 | 4.13, 4.16 | 10.8, 11.1 |
| 1,600 | engine, no flush | 61.5, 62.0 | 28.4, 28.4 | 33.1, 33.6 | 3.96, 4.03 | 10.6, 10.8 |
| 1,600 | engine | 57.0, 57.1 | 26.1, 26.1 | 30.9, 31.0 | 3.83, 3.83 | 10.6, 10.8 |

- **The packet cache saves software 5.6 µs a copy at 400**, 60.7 against 66.3 on 2026-12-25.
  The shared pool hands out the buffer unused for longest, so every packet was written to
  memory the CPU no longer had cached. `rte_thread_register` gives a thread DPDK's
  per-thread cache, which hands out the buffers its own queue last freed.
- **Without the flush the engine saved nothing**, because the Tokio workers cost about
  3 µs more a copy and the pool threads 3 µs more than they need. The engine was
  overwriting packets whose lines a core had just written and still held.
- **The polling thread does some of the engine's collecting**, 2–9% of the packets with the
  flush, and that is not in these figures, so they favour the engine slightly.
- The engine sealed up to 26 million packets a run and failed none. A connection gets its
  engine key after its first key update, within 1,000 packets.

How the cause was found, with software sealing and one thing added to each copy. These
relays have the packet cache; the last three rows have probes, which add about 3 µs to the
workers' 30:

| Added on the pool threads | Tokio workers, µs a copy more |
| --- | --: |
| The same work for the engine, on spare buffers no core wrote | 0 |
| The same, on spare buffers the thread first wrote | 5.7 |
| Writing the spare buffers, with no engine work | 0 |
| The second row, flushing each buffer (`dc civac`) before posting it | 0 |
| Waiting 6.6 µs, holding the connection's lock | 0 |

So neither the engine's memory traffic nor the extra writes do it alone, nor a longer hold
of the lock. The workers take in the same datagrams in the same number of polls and sleeps,
wait no more for locks, and compute as fast, and keeping them off the pool's cores leaves
2.7 µs of the 3.3. That taking those lines back from the cores' caches is what delays the
other cores is inferred from this. No counter readable on the card shows it, and which of
the workers' memory accesses wait was not found. Memory reads do not explain it: they rise
with the flush.

Not covered: joins, keyframes, slow links, and the cost of the flush's extra memory traffic
to anything else on the card. p99 at 400 was higher with the engine, 3.28–3.67 ms against
3.05–3.80. One of the two engine runs at 1,600 dropped 109 incoming packets
while subscribers joined. The hosts'
socket buffers were left as they were, since setting them needs sudo; the relay's DPDK
socket does not use them. The relays measured switch the flush with an environment
variable, which the code on quinn's `dpdk-engine-seal` branch does not have; it always
flushes. Runs, probes, and scripts:
`artifacts/engine-seal-2026-12-25` and `artifacts/engine-cause-2026-12-26`.

## Sealing on the crypto engine without copying the object

2026-12-26. With `QUINN_DPDK_ENGINE=1` the relay drives the engine itself, from the pool's
Arm cores, and costs 16–22% less Arm CPU a copy than software sealing and 7–17% less than
the engine through DPDK above.

Two things differ from the DPDK path:

- **The object is copied once for each sending thread**, not once for each subscriber. A
  subscriber's packet has its own header and first few bytes, and the engine joins them to the
  shared rest through a memory key made when the relay starts.
- **The header is protected before the packet is sealed**, from the first 19 bytes of the
  payload and the key, so no core touches the packet afterwards. The NIC sends the finished
  header and the engine's output as one frame.

CPU per copy in µs, 16 KiB objects, untraced, one relay binary in three settings. 400 is the
median of three interleaved runs, 100 and 1,600 are two each:

| Subscribers | Sealing | Total | Pool threads | Tokio workers | p50, ms | p99, ms |
| --: | --- | --: | --: | --: | --: | --: |
| 100 | software | 66.5, 66.7 | 30.0, 30.5 | 36.5, 36.1 | 1.01, 0.98 | 1.44, 1.43 |
| 100 | engine through DPDK | 60.7, 59.1 | 24.4, 24.2 | 36.3, 34.9 | 0.99, 1.01 | 1.43, 1.38 |
| 100 | engine, shared object | 56.0, 55.1 | 19.5, 18.9 | 36.5, 36.1 | 0.98, 0.97 | 1.39, 1.36 |
| 400 | software | 60.0 | 30.4 | 29.6 | 1.70 | 3.21 |
| 400 | engine through DPDK | 54.3 | 24.3 | 30.0 | 1.70 | 3.18 |
| 400 | engine, shared object | 47.8 | 18.2 | 29.6 | 1.67 | 3.18 |
| 1,600 | software | 61.2, 60.8 | 31.2, 31.2 | 30.0, 29.6 | 4.13, 4.16 | 10.5, 10.9 |
| 1,600 | engine through DPDK | 56.3, 56.8 | 25.7, 26.0 | 30.7, 30.7 | 3.80, 3.80 | 10.8, 10.4 |
| 1,600 | engine, shared object | 47.5, 47.4 | 18.4, 18.3 | 29.1, 29.1 | 3.64, 3.60 | 10.8, 10.2 |

- **Preparing headers early was not enough.** With each subscriber's packets still copied, and
  the header protection mask computed by a whole AEAD call, this path cost 54.8 µs at 400, the
  same as DPDK's. Timers on it gave 1.9 µs a copy to copying the packets into the engine's
  memory and 4.0 to the masks; AES instructions took the masks to 2.2.
- **The workers' cost does not change**, so it is now over 60% of the total.
- **The polling thread's part is not in these figures**: it collected 2–6% of the packets at
  400 and 1,600, and 16–18% at 100, against 9% there through DPDK.
- **p99.9 at 400** was 5.6, 6.0 and 11.7 ms, against 3.5, 5.4 and 6.1 in software.

Checks: 1,360 packets on 17 lanes with 128- and 256-bit keys, header lengths of 9–21 bytes
and a 19-byte payload had the ciphertext, tag and protected header that OpenSSL gives. The
engine sealed up to 26 million packets a run and failed none. With 1,600 subscribers and a
relay that logs each loss Quinn declares, one run in each engine setting lost none of its
26 million packets, so none was corrupted on the way. That run cost 47.8 µs a copy, against
55.9 through DPDK and 60.9 in software.

Limits:

- It needs a BlueField-3 and `CAP_SYS_RAWIO`. DPDK's port 0 on this card is its physical
  function, not the scalable function that the EAL arguments name, so the relay adds a switch
  rule for each of its send queues.
- Each lane keeps up to 256 whole objects alive, until other data takes their place.
- Two of the three runs at 1,600 dropped incoming packets, once each: 1,055 as subscribers
  joined and 1,604 some 16 s later. The other two settings dropped none here, though
  earlier software runs had such drops too. The cause was not looked for.
- Keyframes, joins in mid-stream, slow links, and relaying without the pool were not measured.

Runs: `artifacts/prepared-relay-2026-12-25`. In a relay profile, the setting goes in
`relay_env`, and the EAL arguments do not name the crypto class.

### Acknowledgements without waking a task

2026-12-26. The workers' 30 µs a copy were mostly spent waking each connection's task for its
acknowledgements and handling them. Now a connection that sends from a pool thread keeps small
packets (100 bytes or less) queued until its next send there, which handles them first. This
applies to every `write_chunks_now`, with or without the engine.

- **The connection's timer runs up to 25 ms late while it waits**, which leaves time for the
  next send at 30 frames a second. A send moves the timer without waking the task. If no send
  comes, the task takes in what waited within 75 ms.
- **An acknowledgement that shows a loss should not wait.** It cannot be read before it is
  decrypted, but it lists one more range than the one before, so it is 2 bytes or more longer.
  One that grew that much wakes the task. Guessing wrong costs a wakeup, or the wait.
- **Nothing waits** while the connection has data to send, owes the peer an acknowledgement, or
  has a packet that looks lost.

CPU per copy in µs, 16 KiB objects, engine with the shared object. Each number is one run.
Loss is artificial, on the packets the pool sends:

| Subscribers | Packets lost | Acknowledgements | Total | Pool threads | Tokio workers | p99, ms | p99.9, ms |
| --: | --: | --- | --: | --: | --: | --: | --: |
| 100 | none | wake the task | 55.6 | 19.1 | 36.5 | 1.4 | 1.6 |
| 100 | none | next send | 41.1 | 22.6 | 18.4 | 1.4 | 2.2 |
| 400 | none | wake the task | 48.8, 48.2 | 18.3, 18.0 | 30.4, 30.2 | 3.1, 3.2 | 12.1, 10.2 |
| 400 | none | next send | 35.6, 35.5 | 20.6, 21.0 | 15.0, 14.6 | 3.1, 3.2 | 10.6, 6.0 |
| 400 | 1 in 100,000 | wake the task | 48.2 | 18.1 | 30.1 | 3.2 | 6.7 |
| 400 | 1 in 100,000 | next send | 35.4 | 20.4 | 15.0 | 3.1 | 6.8 |
| 400 | 1 in 1,000 | wake the task | 49.4, 48.6 | 18.2, 18.0 | 31.1, 30.6 | 3.7, 3.1 | 16.1, 27.8 |
| 400 | 1 in 1,000 | next send | 37.1, 36.5 | 20.9, 20.6 | 16.2, 15.9 | 3.6, 3.4 | 34.6, 34.6 |
| 1,600 | none | wake the task | 48.5, 48.5 | 18.6, 18.5 | 29.9, 30.0 | 10.6, 10.5 | 21.0, 23.9 |
| 1,600 | none | next send | 36.1, 35.9 | 22.9, 22.7 | 13.2, 13.1 | 10.9, 10.6 | 23.6, 22.8 |
| 1,600 | 1 in 1,000 | wake the task | 49.6 | 18.8 | 30.8 | 12.3 | 29.9 |
| 1,600 | 1 in 1,000 | next send | 37.3 | 23.0 | 14.3 | 11.8 | 36.2 |

**The cost is a lost last packet.** No later packet shows that the last packet of an object is
missing. The timer used to find it after about 28 ms; now the next object does, after about 37.
In quinn alone over loopback, 6 of 6,000 objects took over 20 ms with 1 packet in 1,000 lost
and 7 do now. With 1 in 100 it was 52 and is now about 100, since the size does not give away
every loss. There a server connection's tasks ran 13,621 times before and 1,889 now without
loss.

**A bug in the fast path made an earlier version collapse.** With 1 packet in 100,000 lost it
cost 167 µs a copy, with a p99 of 231 ms. `has_unsent` says whether a stream has data never
sent, but it also counted lost data waiting to be sent again. `offload_build` sends only new
data, so with lost data queued it went on building empty packets until the congestion window
was full. The relay's BBR window grows to megabytes when it is never filled: in one trace a
single lost packet brought about 88,000 empty ones.

- **Why it showed there:** a connection's task sends lost data again as soon as it finds the
  loss. When a pool thread finds it, it builds packets before the task runs.
- **It was in the fast path from 21 December.** Whether it made tails longer before this change
  is not clear: with 1 in 1,000 lost at 400, p99.9 was 13, 28, 40 and 93 ms before the fix and
  8, 10, 16 and 28 ms after.
- **The fix is one line**, quinn's `f5df1347` of 25 December. The code measured here did not have
  it at first, and found the bug again.

Two ways of handling acknowledgements as they arrive, without the task, did worse, measured
before the fix. In the receiving task it took 37.1–37.5 µs, but p99 at 1,600 was 19 ms. In four
tasks that each take many connections' it took 42.3 and 42.4, with p99 at 15.5 ms at 1,600.

Not covered: loss in bursts or on the way back, frame rates below about 20 a second (where the
next send comes after the timer and the saving should shrink), and software sealing. The loss
injection, the loopback test and the runs' settings are `loss-injection.patch`, `loss.sh` and
`suite` in `artifacts/prepared-relay-2026-12-25/setup`; the runs are `k*` to `w*` beside it.
The measured relay had the loss injection compiled in and turned off where no loss is given.

## Reproducing it

From the workspace, with a hosts file naming the card and winterfell01:

```bash
nix develop --command moq-trace bench --relay moq-dev-moq-dpdk-bf3-fast --hosts HOSTS.toml --no-trace --monitor-peers --subscribers 1600 --warmup-seconds 15 --output OUT
```

Use `--relay moq-dev-moq-dpdk-bf3` for the ordinary relay, and add
`--object-size 12603 --keyframe-size 126030` for keyframes. The profiles' comments list
the card's setup.

The runs behind the tables are `artifacts/e2e-turn-2026-12-23-bf3-*` and
`artifacts/e2e-recv-2026-12-23-bf3-w8-*`, on the machine that ran the benches; `tables.py`
in `artifacts/e2e-turn-2026-12-23-setup` prints the tables from them.
