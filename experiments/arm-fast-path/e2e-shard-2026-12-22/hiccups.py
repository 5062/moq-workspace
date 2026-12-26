"""Per second of each run after the joins: the seconds with copies over 50 ms late, against host monotonic time. Usage: hiccups.py <run>..."""
import json,sys,glob
for r in sys.argv[1:]:
    d=glob.glob(r+"/*/"); 
    if not d: continue
    L=[]
    for l in open(d[0]+"subscriber.log",errors="replace"):
        if l.startswith("MOQ_BENCH_LATENCY "): j=json.loads(l.split(" ",1)[1]); L.append((j["monotonic_ns"]/1e9,dict(map(tuple,j["buckets"]))))
    def q(b,x):
        n=sum(b.values()); a=0
        for k in sorted(b):
            a+=b[k]
            if a>=x*n: return k/1e6
    t0=next(t for t,b in L if b); out=[]; ps=[]
    for (t,b),(u,c) in zip(L,L[1:]):
        e={k:v-b.get(k,0) for k,v in c.items()}
        if u-t0<14 or not sum(e.values()): continue
        ps.append(q(e,.99)); bad=sum(v for k,v in e.items() if k>3.5e7)
        if bad: out.append(f"{u:.1f}(+{u-t0:.0f}s,{bad},max{max(k for k,v in e.items() if v)/1e6:.0f})")
    ps.sort(); print(r.split("2026-12-22-")[-1][:-8],r.split("-")[1],"per-second p99 min/median/max %.1f %.1f %.1f"%(ps[0],ps[len(ps)//2],ps[-1]),*out)
