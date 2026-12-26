"""Subscriber latency before and after the settling point, over the same 20 s runs."""
import json,sys,glob
for run in sys.argv[1:]:
    d=glob.glob(run+"/*/")[0]; L=[json.loads(l.split(" ",1)[1]) for l in open(d+"subscriber.log",errors="replace") if l.startswith("MOQ_BENCH_LATENCY ")]
    L=[(x["monotonic_ns"],dict(map(tuple,x["buckets"]))) for x in L]; first=next(t for t,b in L if b)
    def at(s): return min(L,key=lambda x:abs(x[0]-first-s*1e9))[1]
    def q(a,b,qs):
        h={k:v-a.get(k,0) for k,v in b.items() if v>a.get(k,0)}; n=sum(h.values()); o=[]
        for x in qs:
            c=0
            for k in sorted(h):
                c+=h[k]
                if c>=x*n: o.append(round(k/1e6,2)); break
        return o
    Q=(.5,.9,.99,.999); print(run.split("bf3-")[-1][:-8].ljust(16),"1-8 s",q(at(1),at(8),Q),"  15-23 s",q(at(15),at(23),Q))
