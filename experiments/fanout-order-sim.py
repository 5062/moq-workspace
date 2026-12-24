"""When does each subscriber hold a whole keyframe, by the order a relay sends it in?

Behind docs/proposals/2026-12-24-fanout-scheduling.md. One 126,030-byte keyframe, 8 sending
threads. A send call of k packets costs 6.8 + 2.01k us, the line through the 37 us measured
for 15 packets and the 220 us for 106. Assumes fixed, known link rates, no loss, no round
trip, no congestion window, and no other objects: it ranks orders, it does not predict
latencies. Run: python3 fanout-order-sim.py
"""

PACKETS, THREADS, CHUNK = 106, 8, 15
QUEUE_MS = 5.0  # what a link may have queued before the link-aware order passes it over


def cost_ms(k):
    return (6.8 + 2.01 * k) / 1000


def run(subscribers, links, up_mbps, early, order):
    """Completion times in ms by link rate, send us per copy, and the longest link queue.

    links: rates in Mbps, dealt out to the subscribers in turn.
    early: send packets as they arrive, not once the object is whole.
    order: "copy", whole copies in turn; "arrival", each chunk to every subscriber before the
    next chunk, as an SFU forwards; "link", least time queued on its link first.
    """
    share = subscribers // THREADS
    rate = [links[i % len(links)] for i in range(share)]
    drain, arrive = [9.6 / r for r in rate], 9.6 / up_mbps  # ms per 1,200-byte packet
    sent, link_free = [0] * share, [0.0] * share
    now, cpu, queue = 0.0 if early else PACKETS * arrive, 0.0, 0.0
    live, size = set(range(share)), PACKETS if order == "copy" else CHUNK
    while live:
        have = min(PACKETS, int(now / arrive + 1e-6)) if early else PACKETS
        ready = {i: min(size, have - sent[i]) for i in live}
        ripe = [i for i, k in ready.items() if k == size or (have == PACKETS and k > 0)]
        queued = lambda i: max(0.0, link_free[i] - now)
        go = [i for i in ripe if queued(i) <= QUEUE_MS + 1e-9] if order == "link" else ripe
        if not go:
            waits = [link_free[i] - QUEUE_MS for i in ripe]
            if have < PACKETS:
                waits.append((have + 1) * arrive)
            now = max(now + 1e-6, min(waits))
            continue
        i = min(go, key={"copy": lambda i: i, "arrival": lambda i: (sent[i], i),
                         "link": lambda i: (queued(i), sent[i], i)}[order])
        k = ready[i]
        now += cost_ms(k)
        cpu += cost_ms(k)
        link_free[i] = max(link_free[i], now) + k * drain[i]
        queue = max(queue, (link_free[i] - now) / drain[i])
        sent[i] += k
        if sent[i] == PACKETS:
            live.discard(i)
    done = {r: sorted(t for t, own in zip(link_free, rate) if own == r) for r in links}
    return done, cpu / share * 1000, queue


def at(times, q):
    return times[max(0, round(len(times) * q) - 1)]


def main():
    done, cpu, _ = run(1600, [1e6], 1e6, False, "copy")
    assert 43 < at(done[1e6], 0.99) < 45 and abs(cpu - 220) < 1, "200 copies of 0.22 ms are 44 ms"
    print("Keyframe p50/p99 in ms by link rate; 25 Mbps uplink; [longest link queue, packets]")
    rows = [("whole object, copy by copy", False, "copy"), ("whole object, link order", False, "link"),
            ("early, SFU order", True, "arrival"), ("early, link order", True, "link")]
    for subscribers in (400, 1600, 2400):
        for links in ([10], [25], [100], [10, 100]):
            print(f"\n{subscribers} subscribers, {' and '.join(map(str, links))} Mbps")
            for name, early, order in rows:
                done, cpu, queue = run(subscribers, links, 25, early, order)
                cells = "  ".join(f"{r}: {at(t, .5):.0f}/{at(t, .99):.0f}" for r, t in done.items())
                print(f"  {name:28}{cells:28}{cpu:.0f} us/copy  [{queue:.0f}]")


if __name__ == "__main__":
    main()
