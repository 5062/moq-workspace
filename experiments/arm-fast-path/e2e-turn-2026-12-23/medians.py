"""Medians [min-max] over rounds 1-3 per relay, size and shape, and Stage 2 against the ordinary relay."""
import json,glob,re,statistics as st
M={}; P={"w8":"e2e-recv-2026-12-23-bf3-w8","w12":"e2e-recv-2026-12-23-bf3-w12","w12now":"e2e-turn-2026-12-23-bf3-w12","fast8":"e2e-turn-2026-12-23-bf3-fast8"}
for k in ("flat","kf"):
  for s in (100,200,400,800,1600):
    for v in ("w8","w12","w12now","fast8"):
        R=[]
        for d in sorted(glob.glob(f"{P[v]}-{k}-s{s}-[123]-notrace/*/")):
            m=json.load(open(d+"monitoring-summary.json")); o=m["total_objects_per_second"]; c=sum(t["mean_cpu_cores"] for t in m["threads"] if t["role"]=="relay" and "dpdk" not in t["name"])
            log=re.sub(r"\x1b\[[0-9;]*m","",open(d+"relay.log",errors="replace").read()); dr=[int(x) for x in re.findall(r"rx_inbox_full=(\d+)",log)]
            sub=re.sub(r"\x1b\[[0-9;]*m","",open(d+"subscriber.log",errors="replace").read()); mm=sum(map(int,re.findall(r"mismatches=(\d+)",sub))); g=int(re.findall(r"groups_short=(\d+)",sub)[-1])
            R.append((o/30/s,c/o*1e6,{L["objects"]:L for L in m["latency"]},max(dr,default=0),mm,g,c))
        if not R: continue
        f=lambda X,p=1:f"{st.median(X):6.{p}f} [{min(X):.{p}f}-{max(X):.{p}f}]"
        M[k,s,v]={"cpu":st.median(r[1] for r in R)}
        print(f"== {k} {s} {v} n={len(R)} delivered {min(r[0] for r in R):.2%}-{max(r[0] for r in R):.2%} cores {st.median(r[6] for r in R):.2f} CPU {f([r[1] for r in R])} drops {[r[3] for r in R]} mism {sum(r[4] for r in R)} short {sum(r[5] for r in R)}")
        for q in (("all",) if k=="flat" else ("all","keyframe","other")):
            for n in ("p50","p90","p99","p999"): M[k,s,v][q,n]=st.median(r[2][q][n+"_ns"]/1e6 for r in R)
            print(f"   {q:8}"," ".join(f"{n} {f([r[2][q][n+'_ns']/1e6 for r in R],2 if n=='p50' else 1)}" for n in("p50","p90","p99","p999")))
print("Stage 2 against the ordinary relay, lower by:")
for (k,s,v),b in M.items():
    if v=="fast8": continue
    F=M[k,s,"fast8"]; print(f"  {k:4} {s:4} vs {v:3}"," ".join(f"{'/'.join(x) if isinstance(x,tuple) else x} {1-F[x]/b[x]:.0%}" for x in b if x=="cpu" or x[1] in("p50","p99")))
