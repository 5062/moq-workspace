# Hardware-Offloaded Media over QUIC Relays

<!-- Draft. Numbers come from artifacts/phase0-*, artifacts/arch-*, artifacts/doca-aes-gcm-bench,
     and experiments/dpa-aes/*-2026-12-01.txt. [TBD] marks results the prototype must still produce. -->

## 1 Introduction

Live media is moving onto QUIC. Media over QUIC Transport (MoQT) [MoQT] carries
low-latency streaming, conferencing, and broadcast over a publish/subscribe model.
Publishers send tracks of objects, subscribers request them, and a tree of relays
sits in between. Each relay receives an object once and sends it once per
subscriber. A relay's cost therefore grows with the number of copies, not the
number of objects, and that per-copy cost sets both how many viewers one machine
can serve and how long the last viewer waits.

QUIC makes each copy expensive. A relay terminates QUIC on every hop, so it cannot
clone a packet and rewrite an address the way an IP multicast router or an RTP
forwarder can. Every copy goes out on its own connection, which has its own
AEAD keys, header-protection key, packet-number space, connection IDs, stream
offsets, and congestion window [RFC9000, RFC9001]. The payload bytes are the same
for every subscriber, but the relay must still frame, number, seal, and
header-protect each copy separately. It must also keep each copy as in-flight
data until that subscriber acknowledges it. WebRTC selective forwarding units
have already moved per-receiver SRTP re-encryption onto SmartNICs and switches
[eXpressSFU, Scallop]. Those systems forward unreliable RTP. Neither handles
QUIC's per-connection packet protection or its reliable stream state, and neither
uses the on-path processor of a modern data processing unit (DPU). IO-TCP [IO-TCP]
splits a TCP stack the way we split QUIC. The host keeps congestion control and
retransmission decisions, and the SmartNIC turns descriptors into data packets.
But it sends each payload over one connection, and its QUIC variant is an
unencrypted sketch.

We ask whether a MoQT relay can push its per-copy transmit work into the network
card while QUIC and MoQT state stay in software. We study this on an NVIDIA
BlueField-3 DPU, which combines general-purpose Arm cores, an on-path datapath
accelerator (DPA) of many small RISC-V hardware threads, and an AES-GCM engine.
Our starting point is the open-source moq-dev relay over the Quinn QUIC stack,
which we instrumented end to end. We run it in four placements: on an
x86 host or on the DPU's Arm cores, each with either the kernel UDP socket or a
DPDK socket we added to Quinn.

Our measurements show three things.

**Per-copy cost is flat, and it sets the tail.** With 16 KiB objects at 30 objects
per second, the relay on the BlueField-3 Arm cores spends about 170 µs of CPU per
copy, and this barely changes from 100 to 800 subscribers (166–187 µs). Because
an object's copies queue behind one another across the worker threads, p99
forwarding latency grows by about 32 µs per subscriber, reaching 12.7 ms at 400
subscribers. Any reduction in per-copy work shortens the tail directly.

**The DPU's Arm cores are a credible relay platform, but only with kernel bypass.**
At 100 subscribers, the relay on the Arm cores with DPDK forwards objects with a
p99 in-relay latency of 2.3 ms, the lowest of the four placements; the x86 host
with DPDK reaches 2.6 ms. On the kernel socket, the same Arm cores reach 4.5 ms.
On identical traced workloads, the x86 host and the Arm cores cost about the same
per copy with DPDK, and on the x86 host the kernel socket costs 1.6–2× more. Moving the
relay onto the card loses nothing, which makes the card's accelerators the next
place to look.

**Crypto offload alone is not enough.** QUIC packet protection is the most obvious
per-copy operation to offload, and the BlueField-3 engine is fast at it. For
1,200-byte AES-128-GCM packets, one Arm core driving the engine seals 9.5 million
packets per second (91 Gbit/s). Software AES-GCM on one Arm core seals 1.26
million. The Arm CPU spent per sealed packet falls from about 1.03 µs to about
0.21 µs, and stays there from one connection key to 16,384. But each seal takes
about 3 µs instead of 0.8 µs. A second core or a second physical function adds
almost no throughput. Current firmware cannot seal one shared plaintext under
many keys: the payload must first be copied into every copy's buffer. Most
importantly, encryption accounts for at most about 13% of the relay's per-copy
CPU, and framing plus encryption for at most about 25%. Swapping software AES
for the engine therefore removes a small slice of the cost while adding latency
to every packet.

These results point to a different split. Instead of offloading one primitive, we
offload one path: the **first transmission of live stream data**. The Arm cores
keep everything stateful and rare: the handshake, key updates, ACK processing,
loss detection, retransmission, congestion and flow control, and all MoQT session
and subscription state. For each live object, the relay writes the payload once
into memory the card can reach. It then posts a single fan-out descriptor that
lists, for every subscriber the congestion controller has cleared, the
connection's keys, a pre-allocated packet-number range, the destination
connection ID, and the stream ID and offset. The DPA and the crypto engine build,
seal, header-protect, and transmit those packets. Completions report which packet
numbers carried which stream bytes, so Quinn records them as in-flight data and
its unmodified recovery logic handles ACKs and loss.

Making this split sound raises problems that RTP offload does not face:

- **Congestion control must stay authoritative.** The card may send only within
  the credit software granted, so offload cannot become a way around the
  congestion window or the pacer.
- **Packet numbers must stay monotonic per connection** even though software and
  hardware both send on it. Ranges are allocated before posting, and unused
  numbers are skipped, which QUIC allows.
- **Per-connection state must fit the DPA's cache.** The DPA is weak per thread
  and slows sharply once its working set spills [BF3-DPA, DPA-Store]. The number
  of subscribers whose hot state fits is a first-order limit.
- **Crypto placement is unsettled.** The GCM engine is not inline and does not
  expose QUIC header protection. We compare sealing on the engine, in software
  on DPA threads, and on the Arm cores with the DPA only transmitting.
- **Observability crosses processors.** Attributing latency across the Arm cores,
  the DPA, and the engine needs timestamps from each, mapped onto one clock with a
  known error bound.

This paper makes the following contributions:

1. A per-phase, per-copy characterization of an open-source MoQT relay in four
   placements, x86 and DPU Arm, kernel and DPDK, built on cross-provider tracing
   that correlates relay, QUIC, and packet events by connection, stream, and
   byte range (§3).
2. A characterization of the BlueField-3 AES-GCM engine as a QUIC fan-out sealer:
   throughput, latency, Arm CPU per packet, scaling with connection-key count,
   and the firmware limits that rule out sealing a shared plaintext (§4).
3. The design of a split QUIC transmit path that moves first transmissions of
   live MoQT objects to the DPA and crypto engine while congestion control, loss
   recovery, and MoQT state stay in software, together with a prototype in Quinn
   and moq-dev that interoperates with unmodified QUIC clients (§5). [TBD:
   prototype and interoperability tests.]
4. An evaluation of subscribers served per Arm core at a fixed p99 forwarding
   latency, against host and on-card software baselines, and of the design's
   sensitivity to loss, fan-out skew, and keyframe bursts (§6). [TBD: headline
   result.]

The rest of the paper is organized as follows. §2 reviews MoQT relaying, QUIC
packet protection, and the BlueField-3. §3 and §4 present the measurements that
motivate the design. §5 describes the design and §6 evaluates it. §7 discusses
related work and §8 concludes.

## 2 Background

### 2.1 MoQT relays

MoQT organizes media into *tracks*, such as one rendition of a video feed. A
track is a sequence of *groups*, each normally starting at a point a decoder can
join, such as a keyframe. A group is made up of *objects*, the unit a relay
forwards, typically one encoded frame. Objects travel on QUIC unidirectional
streams: each subgroup stream opens with a header that names its track, group, and
subgroup, then carries the objects in order, each as a short header followed by
its payload. Because groups use separate streams, a late or lost group does not
block the next one, and a relay can drop a stale group by resetting its stream.
MoQT also defines datagram delivery, priorities, and delivery timeouts. Our
workloads use subgroup streams.

A relay is a full MoQT endpoint on each side. It terminates the publisher's QUIC
connection and each subscriber's, authorizes requests, collapses identical
subscriptions into one upstream subscription, and caches recent groups so new
subscribers can join without asking the publisher. Following the taxonomy we use
across implementations, the steady-state object path has six phases:

| Phase | Work | Runs |
| --- | --- | --- |
| 1. Transport receive | Decrypt packets, reassemble stream bytes | Once per object |
| 2. MoQT decode | Parse subgroup and object headers, read payload | Once per object |
| 3. Relay-state commit | Insert the object into the shared track/group cache, wake readers | Once per object |
| 4. Fan-out and selection | Find interested subscriptions, apply windows, priority, cancellation | Once per copy |
| 5. MoQT encode and write | Open or reuse the subscriber's stream, encode headers, write payload | Once per copy |
| 6. Transport transmit | Packetize stream data, seal, protect headers, send datagrams | Once per copy |

The seam between phases 3 and 4 divides work done once per object from work done
once per copy. With *N* subscribers, phases 4–6 run *N* times, and the relay
also processes the ACKs that each copy draws back. Phases 1–3 are fixed per
object, so at any real fan-out phases 4–6 and ACK processing dominate.

We study moq-dev, an open-source MoQT relay written in Rust on the Tokio runtime
and the Quinn QUIC stack. Ingress tasks parse objects into a shared
broadcast/track/group/frame model. On egress, each subscription runs as its own
task: it reads frames from the shared model, opens a subscriber-specific stream
at the subscription's priority, encodes object headers, and writes payload chunks
into Quinn. Quinn then turns those writes into packets on whichever worker thread
drives that connection. The relay's per-copy work is therefore spread across
Tokio's worker threads, and copies of one object queue behind each other there.
This queueing is what makes per-copy cost show up as tail latency (§3).

### 2.2 What QUIC does to every copy

QUIC encrypts nearly everything above UDP, and every connection has its own keys
[RFC9000, RFC9001]. Two subscribers receiving the same object therefore get
packets that share no bytes on the wire. Sending one copy of an object in
1-RTT packets takes these steps, all per connection:

1. **Packetize.** Build a short header: a flags byte, the subscriber's
   destination connection ID, and the next packet number, encoded in 1–4 bytes.
   Append a STREAM frame naming the subscriber's stream ID and the byte offset in
   that stream, then as much of the object as fits. Each connection allocates its
   own stream IDs and offsets, so the frame headers differ per copy even when the
   payload bytes do not. Acknowledgment and flow-control frames may be added to
   the same packet.
2. **Seal.** Encrypt the payload with AEAD, normally AES-128-GCM. The nonce is
   the connection's IV XORed with the packet number, and the associated data is
   the header. Packet numbers must never repeat within a connection's packet
   number space, because a repeated nonce under one key breaks GCM.
3. **Protect the header.** Take a 16-byte sample of the ciphertext, encrypt it
   with one AES-ECB block under the connection's separate header-protection key,
   and XOR the result over the packet number and the low bits of the flags byte.
   This step depends on the sealed output, so it cannot start before step 2
   finishes.
4. **Record and transmit.** Remember which stream bytes the packet carried, so
   that a loss can be repaired, then hand the datagram to the socket.

Reliability adds per-copy state that outlives transmission [RFC9002]. Each sent
packet stays in the sender's in-flight set until it is acknowledged or declared
lost. QUIC never retransmits a packet: it resends the lost *frames* in a new
packet with a new number. Congestion control and pacing decide when each
connection may send, and stream and connection flow control decide how much.
Every subscriber's ACKs must be decrypted, parsed, and matched against the
in-flight set. For a 16 KiB object, one copy is about 15 full-size packets, so
the relay seals and header-protects about 15 packets per subscriber per object,
and processes the ACKs that come back.

Two properties of this path shape the design in §5. First, the work splits into
a part that is stateless given its inputs and a part that is not. Given a key,
IV, header-protection key, connection ID, packet number, stream ID, and offset,
building and protecting a packet is a pure function of the payload. Deciding
*whether* to send, and keeping track of what was sent, needs the connection's
full recovery and congestion state. Second, the stateless part needs little
state per copy. The hot inputs are two 16-byte keys, a 12-byte IV, a connection
ID of up to 20 bytes, and a packet-number cursor, stream ID, and offset of 8 bytes
each: about 90 bytes per subscriber. 16,384 subscribers need about 1.4 MB.

### 2.3 BlueField-3

The NVIDIA BlueField-3 is a DPU: a network adapter that also carries its own
processors and memory, running its own Linux. The parts that matter here are:

- **Arm cores.** Up to 16 Arm Cortex-A78 cores with the ARMv8 cryptography
  extensions, running ordinary user-space software. In DPU mode, the host's
  traffic passes through an embedded switch the Arm side controls, and the Arm
  cores can open their own ports on it. [cite]
- **Datapath accelerator (DPA).** A cluster of RISC-V cores with many hardware
  threads (16 cores, 256 threads [BF3-DPA]) sitting on the packet path. DPA
  programs are written against FlexIO or DOCA DPA and react to packet arrivals
  and completion events with low latency. Each thread is much weaker than an Arm
  core, and performance drops sharply once a program's working set exceeds the
  DPA's caches [BF3-DPA, DPA-Store].
- **Crypto engines.** The card can encrypt IPsec and TLS records inline [cite], and
  exposes a look-aside memory-to-memory AES-GCM engine through DOCA and through
  DPDK's mlx5 crypto driver [DPDK-mlx5]. Neither knows about QUIC. The look-aside
  engine treats each packet as an independent operation: software posts a
  buffer, key, IV, and associated data, and later polls for the sealed result.
  It does not perform QUIC header protection, which needs the AES-ECB block of
  §2.2.

The Arm cores can run a relay unchanged, so moving the relay from the host onto
the card is a deployment change. The DPA and the crypto engine cannot run a QUIC
stack: they need work posted to them in a form they can process without the
connection's state. The rest of this paper asks how much of a relay's per-copy
work can be given that form.

### 2.4 Kernel bypass on the relay

Quinn normally sends through the kernel's UDP socket, batching packets with
segmentation offload where the kernel supports it. To separate the cost of the
kernel's network stack from the cost of QUIC itself, we added a DPDK socket to
Quinn. It builds Ethernet, IPv4, and UDP headers itself and writes each frame
straight into a DPDK packet buffer. Each sending thread transmits on its own
queue, and one dedicated thread busy-polls the receive queue and hands datagrams
to the endpoint. The relay needs no source changes to use it: Quinn's Tokio
runtime returns the DPDK socket in place of a UDP socket when it is configured
at launch. On the BlueField-3, the socket opens a port on the bridge that joins
the card's physical port to the host, so publishers and subscribers reach a
relay on the Arm cores and one on the host behind it at the same network
addresses. The cost is the polling thread, which occupies one core whether or
not traffic arrives.

## References (working list)

- [MoQT] IETF, *Media over QUIC Transport*, Internet-Draft.
- [RFC9000] J. Iyengar, M. Thomson, *QUIC: A UDP-Based Multiplexed and Secure Transport*, RFC 9000, 2021.
- [RFC9001] M. Thomson, S. Turner, *Using TLS to Secure QUIC*, RFC 9001, 2021.
- [RFC9002] J. Iyengar, I. Swett, *QUIC Loss Detection and Congestion Control*, RFC 9002, 2021.
- [DPDK-mlx5] DPDK, *MLX5 Crypto Driver*. https://doc.dpdk.org/guides/cryptodevs/mlx5.html
- [eXpressSFU] Tran et al., NSDI 2026. https://www.usenix.org/system/files/nsdi26-tran.pdf
- [IO-TCP] T. Kim, D. M. Ng, J. Gong, Y. Kwon, M. Yu, K. Park, *Rearchitecting the TCP Stack for I/O-Offloaded Content Delivery*, NSDI 2023. https://www.usenix.org/system/files/nsdi23-kim-taehyun.pdf
- [Scallop] SIGCOMM 2025. https://www.cs.princeton.edu/~jrex/papers/sfu25.pdf
- [BF3-DPA] BlueField-3 DPA characterization, ICNP 2024. https://arxiv.org/html/2402.03041v4
- [DPA-Store] Schimmelpfennig et al., OSDI 2026. https://www.usenix.org/system/files/osdi26-schimmelpfennig.pdf
