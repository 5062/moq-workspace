"""One line per run directory: relay CPU without the DPDK poller, and the subscriber's latency."""
import json,glob,sys
for r in sys.argv[1:]:
    d=glob.glob(r+"/*/"); 
    if not d: print(r,"none"); continue
    d=d[0]; m=json.load(open(d+"monitoring-summary.json")); o=m["total_objects_per_second"]; L=m["latency"][0]
    T=[t for t in m["threads"] if t["role"]=="relay" and "dpdk" not in t["name"]]; c=sum(t["mean_cpu_cores"] for t in T); p=sum(t["mean_cpu_cores"] for t in T if "fanout" in t["name"])
    print(f"{r.split('bf3-')[-1][:-8]:22} obj/s {o:7.0f} cores {c:5.2f} pool {p:4.2f} us/copy {c/o*1e6:6.1f} ms",*(f"{L[k]/1e6:7.2f}" for k in("p50_ns","p90_ns","p99_ns","p999_ns","max_ns")),"drops",sum("DPDK drops" in l for l in open(d+"relay.log",errors="replace")))
