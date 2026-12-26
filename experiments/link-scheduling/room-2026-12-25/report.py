"""report.py: stage 2's table, medians over the runs of each cell with the range of keyframe p99.

Packets offered to the links per object delivered stand in for retransmissions, which the
relay does not count: a relay that resends nothing offers the least."""
import json, pathlib, re, statistics as st, sys
A = pathlib.Path("/home/USER/moq-workspace/artifacts"); pre = "room-2026-12-25-"
cells = {}
for ok in sorted(A.glob(pre + "*.ok")):
    n = ok.name[len(pre):-3]; relay, subs, link, rep = re.match(r"(.+)-s(\d+)-l([\d+]+)-(\d)$", n).groups()
    out = A / (pre + n); d = json.load(open(next(out.rglob("monitoring-summary.json")))); a, b = json.load(open(A / f"{pre}{n}.window"))
    r = {"run": n, "objs": d["total_objects_per_second"] / (30 * int(subs))}
    c = next(x["mean_cpu_cores"] for x in d["resources"] if x["role"] == "relay"); r["cores"] = c; r["cpu"] = c / d["total_objects_per_second"] * 1e6
    for x in d["latency"]:
        r[x["connections"], x["objects"]] = (x["p50_ns"] / 1e6, x["p99_ns"] / 1e6); r["n", x["connections"], x["objects"]] = x["frames"]
    dt = b["t"] - a["t"]
    for i, l in enumerate(("even", "odd")):
        sent, drop = b[l][1] - a[l][1], b[l][2] - a[l][2]
        objs = sum(x["objects_per_second"] for x in d["deliveries"] if x["connection"] % 2 == i) * dt
        r["drop", l] = 100 * drop / (sent + drop); r["offered", l] = (sent + drop) / objs
    r["card"] = b["card"] - a["card"]; r["load"] = b["load"]
    log = re.sub(r"\x1b\[[0-9;]*m", "", next(out.rglob("relay.log")).read_text())
    m = re.findall(r"rx_inbox_full=(\d+) rx_missed=(\d+)", log); r["inbox"], r["missed"] = map(int, m[-1]) if m else (0, 0)
    cells.setdefault((int(subs), link, relay), []).append(r)
if "-v" in sys.argv:
    for k in sorted(cells):
        for r in cells[k]: print(r["run"], " ".join(f"{l} kf {r[l,'keyframe'][0]:.0f}/{r[l,'keyframe'][1]:.0f} other {r[l,'other'][0]:.1f}/{r[l,'other'][1]:.0f} drop {r['drop',l]:.2f}%" for l in ("even", "odd")), f"cpu {r['cpu']:.0f} card {r['card']} inbox {r['inbox']} missed {r['missed']} objs {r['objs']:.3f} load {r['load']}")
order = {"10+10": 0, "25+25": 1, "100+100": 2, "10+100": 3}
print("subs link class relay runs | keyframe p50 p99 (range) | other p50 p99 | drop% offered/obj | cpu/copy us cores | card inbox missed | delivered")
for (s, l, relay) in sorted(cells, key=lambda k: (k[0], order[k[1]], k[2])):
    rs = cells[s, l, relay]; med = lambda f: st.median(f(r) for r in rs)
    for cls, name in ((("all", "all"),) if l != "10+100" else (("even", "slow"), ("odd", "fast"))):
        k99 = [r[cls, "keyframe"][1] for r in rs]; both = ("even", "odd") if cls == "all" else (cls,)
        avg = lambda key: med(lambda r: st.mean(r[key, x] for x in both))
        print(f"{s:5} {l:7} {name:4} {relay:12} {len(rs)} | {med(lambda r: r[cls,'keyframe'][0]):6.1f} {st.median(k99):6.1f} ({min(k99):.0f}-{max(k99):.0f}) | {med(lambda r: r[cls,'other'][0]):5.1f} {med(lambda r: r[cls,'other'][1]):6.1f} | {avg('drop'):5.2f} {avg('offered'):6.2f} | {med(lambda r: r['cpu']):4.0f} {med(lambda r: r['cores']):5.2f} | {med(lambda r: r['card']):.0f} {med(lambda r: r['inbox']):.0f} {med(lambda r: r['missed']):.0f} | {med(lambda r: r['objs']):.4f}")
