"""One line per run: delivery, relay CPU without the DPDK poller, and the subscriber's latency. Run from artifacts/."""
import json,glob
for s in (100,200,400,800,1600):
    for v in ("baseline","fast8"):
        for n in (1,2,3):
            d=glob.glob(f"e2e-stage4-2026-12-22-bf3-{v}-s{s}-{n}-notrace/*/")[0]
            m=json.load(open(d+"monitoring-summary.json")); o=m["total_objects_per_second"]; L=m["latency"][0]
            T=[t for t in m["threads"] if t["role"]=="relay" and "dpdk" not in t["name"]]; c=sum(t["mean_cpu_cores"] for t in T)
            pool=sum(t["mean_cpu_cores"] for t in T if "fanout" in t["name"])
            sub=sum(t["mean_cpu_cores"] for t in m["threads"] if t["role"]=="subscriber")
            low=min(x["objects_per_second"] for x in m["deliveries"]); drops=sum("DPDK drops" in l for l in open(d+"relay.log",errors="replace"))
            print(f"{v:8} {s:5} {n} obj/s {o:8.0f} ({o/s/30:.3f}) slowest {low:5.1f} cores {c:5.2f} pool {pool:4.2f} us/copy {c/o*1e6:6.1f} ms",*(f"{L[k]/1e6:7.2f}" for k in("p50_ns","p90_ns","p99_ns","p999_ns","max_ns")),f"sub cores {sub:5.1f} drops {drops}")
