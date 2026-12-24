#!/usr/bin/env python3
"""Classify a moq-dev relay profile by what a per-object fan-out descriptor replaces.

    perf script -i perf.data --no-inline -F comm,tid,ip,sym | perf-classify.py --copies 240000

--copies is copies delivered while perf recorded (subscribers x fps x seconds).
Each worker sample goes to the first rule that matches a frame, walking from the
leaf outward, so shared leaves (memcpy, AES, locks) take their caller's class.
"""
import argparse
import collections
import re
import sys

# (class, bucket, regex over the raw, mangled symbol). Order matters within a frame.
RULES = [(c, b, re.compile(r)) for c, b, r in [
    ("hygiene", "instrumentation", r"quic_trace_|moq_trace|ObjectTrace|TransportCall|tracing_subscriber|tracing_core"),
    ("hygiene", "software checksum", r"checksum|cksum"),
    ("kept", "ACK and receive", r"handle_event|handle_decode|process_decrypted_packet|process_payload|on_ack_received"
                                r"|on_packet_acked|received_ack_of|decrypt_packet|aes_gcm_dec_kernel|unprotect_header|SendBuffer3ack|PacketSpace4take|poll_recv|recvmmsg|4recv\b|EndpointDriver|poll_socket"),
    ("kept", "sent-packet tracking", r"PacketSpace4sent|PathData4sent|SentPacket|finish_and_track"),
    ("kept", "timer re-arming", r"tokio4time|Sleep5reset|reregister"),
    ("kept", "congestion, pacing, loss timers", r"space_can_send|congestion|pacing|Pacer|detect_lost|loss_detection|on_loss|PacketSpace\w*can_send"),
    ("removed", "seal and header protection", r"PacketBuilder6finish|encrypt_in_place|aes_gcm_enc_kernel"),
    ("removed", "transmit", r"try_send|sendmsg|4send\b|dpdk|rte_|rts_ring|mlx5|qd_tx_"),
    ("removed", "packet building", r"write_stream_frames|PacketBuilder|populate_packet|poll_transmit|offload_build|write_offload_frame|write_chunks_now|send_now"),
    ("hygiene", "idle re-polls (and ingest)", r"accept_uni|accept_bi|SendBandwidth|AdapterRecv|RecvStream|recv_stream|has_more|decode_maybe"),
    ("removed", "MoQ serve the copy", r"run_group|write_object_header|AdapterSend|SendStream|send_stream|poll_read_frames|GroupState|8consumer|serve_parked|6fanout"),
    ("removed", "MoQ per-subscriber wakeups", r"kio6waiter|WaiterList|futures_unordered|FuturesUnordered"),
    ("hygiene", "idle re-polls (and ingest)", r"DriverState4poll|moq_net7session|moq_net4ietf"),
    ("ambiguous", "connection driver", r"ConnectionDriver"),
    ("ambiguous", "thread park and wake", r"park|Condvar|parking_lot|epoll|notify|wake_by"),
    ("ambiguous", "tokio scheduling, parking, unplaced", r"tokio|parking_lot|park|epoll"),
]]


def classify(frames):
    for sym in frames:
        for cls, bucket, rx in RULES:
            if rx.search(sym):
                return cls, bucket
    return "unknown", frames[0] if frames else "?"


# An ACK's decryption is kept work; a sent packet's seal is removed work.
assert classify(["aws_lc_0_gcm", "decrypt_packet_body", "handle_decode", "ConnectionDriver"])[0] == "kept"
assert classify(["aws_lc_0_gcm", "encrypt_in_place", "PacketBuilder6finish", "finish_and_track"])[0] == "removed"
assert classify(["BTreeMap", "PacketSpace4sent", "finish_and_track", "poll_transmit"])[1] == "sent-packet tracking"

ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
ap.add_argument("--copies", type=float, required=True, help="copies delivered while perf recorded")
ap.add_argument("--hz", type=float, default=999, help="perf sampling frequency")
ap.add_argument("--workers", default="tokio-rt-worker", help="thread name prefix to classify")
args = ap.parse_args()

counts, other_threads, total = collections.Counter(), collections.Counter(), 0
for block in sys.stdin.read().split("\n\n"):
    lines = block.strip().split("\n")
    if len(lines) < 2:
        continue
    comm = lines[0].rsplit(None, 1)[0].strip()
    if not comm.startswith(args.workers):
        other_threads[comm] += 1
        continue
    frames = [f.split(None, 1)[1] for f in lines[1:] if len(f.split(None, 1)) > 1 and "[unknown]" not in f]
    counts[classify(frames)] += 1
    total += 1

us = lambda n: n / args.hz * 1e6 / args.copies
by_class = collections.Counter()
for (cls, bucket), n in sorted(counts.items(), key=lambda kv: (kv[0][0] == "unknown", kv[0][0], -kv[1])):
    by_class[cls] += n
    if cls != "unknown":
        print(f"{cls:10} {bucket:34} {100 * n / total:5.1f}%  {us(n):6.1f} us/copy")
unknown = [(n, b) for (c, b), n in counts.items() if c == "unknown"]
print(f"{'unknown':10} {len(unknown)} distinct leaves{'':17} {100 * by_class['unknown'] / total:5.1f}%  {us(by_class['unknown']):6.1f} us/copy")
for n, b in sorted(unknown, reverse=True)[:8]:
    print(f"{'':10}   {100 * n / total:4.1f}%  {b[:90]}")
print()
for cls in ("removed", "kept", "ambiguous", "hygiene", "unknown"):
    print(f"{cls:10} {100 * by_class[cls] / total:5.1f}%  {us(by_class[cls]):6.1f} us/copy")
print(f"{'workers':10} 100.0%  {us(total):6.1f} us/copy   ({total} samples)")
r, k, a = by_class["removed"], by_class["kept"], by_class["ambiguous"]
if r + k + a:
    print(f"f = removed / (removed + kept): {100 * r / (r + k + a):.0f}% to {100 * (r + a) / (r + k + a):.0f}% "
          "(ambiguous counted as kept, then as removed)")
for comm, n in other_threads.most_common(5):
    print(f"other thread {comm}: {n} samples, {n / args.hz / (total / args.hz) :.2f}x the workers' CPU")
