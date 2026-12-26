"""Medians per relay variant and size of the improved comparison, with the spread of CPU per copy."""
import json,glob,statistics as st
for s in (100,200,400,800,1600):
    for v in ("w8","w10","w12","w15","fast8"):
        X=[]
        for d in sorted(glob.glob(f"e2e-stage4b-2026-12-22-bf3-{v}-step3-s{s}-?-notrace/*/")):
            m=json.load(open(d+"monitoring-summary.json")); o=m["total_objects_per_second"]; L=m["latency"][0]
            c=sum(t["mean_cpu_cores"] for t in m["threads"] if t["role"]=="relay" and "dpdk" not in t["name"])
            X.append([o,c,c/o*1e6]+[L[k]/1e6 for k in("p50_ns","p90_ns","p99_ns","p999_ns")])
        if X:
            M=[st.median(x) for x in zip(*X)]; print(f"{s:5} {v:6} n={len(X)} obj/s {min(x[0] for x in X):6.0f}-{max(x[0] for x in X):6.0f} cores {M[1]:.2f} us {M[2]:6.1f} [{min(x[2] for x in X):.1f}-{max(x[2] for x in X):.1f}] p50 {M[3]:.2f} p90 {M[4]:.2f} p99 {M[5]:.2f} [{min(x[5] for x in X):.1f}-{max(x[5] for x in X):.1f}] p999 {M[6]:.1f}")
