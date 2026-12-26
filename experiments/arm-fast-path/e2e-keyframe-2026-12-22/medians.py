"""Medians with [min-max] per relay, size, shape and object kind."""
import json,glob,re,statistics as st
for k in ("kf","flat"):
  for s in (100,400,1600):
    for v in ("w8","w10","w15","fast8"):
        R=[]
        for d in sorted(glob.glob(f"e2e-keyframe-2026-12-22-bf3-{v}-{k}-s{s}-?-notrace/*/")):
            m=json.load(open(d+"monitoring-summary.json")); o=m["total_objects_per_second"]; c=sum(t["mean_cpu_cores"] for t in m["threads"] if t["role"]=="relay" and "dpdk" not in t["name"])
            dr=[int(x) for x in re.findall(r"rx_inbox_full\D*?=\D*?(\d+)",re.sub(r"\x1b\[[0-9;]*m","",open(d+"relay.log",errors="replace").read()))]
            sub=re.sub(r"\x1b\[[0-9;]*m","",open(d+"subscriber.log",errors="replace").read()); g=re.findall(r"groups_short=(\d+)",sub)[-1]; mm=sum(map(int,re.findall(r"mismatches=(\d+)",sub)))
            R.append((o,c,c/o*1e6,max(dr,default=0),int(g),mm,{L["objects"]:L for L in m["latency"]}))
        if not R: continue
        f=lambda X,p=1:f"{st.median(X):.{p}f} [{min(X):.{p}f}-{max(X):.{p}f}]"
        print(f"== {k} {s} {v} n={len(R)} obj/s {f([r[0] for r in R],0)} cores {st.median(r[1] for r in R):.2f} us {f([r[2] for r in R])} acks dropped {[r[3] for r in R]} short {[r[4] for r in R]} mismatches {sum(r[5] for r in R)}")
        for q in ("all","keyframe","other"): print(f"   {q:8}"," ".join(f"{n} {f([r[6][q][n+'_ns']/1e6 for r in R],2 if n=='p50' else 1)}" for n in("p50","p90","p99","p999")), "delivered",[r[6][q]["frames"] for r in R])
