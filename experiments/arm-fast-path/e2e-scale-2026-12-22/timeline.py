"""Per-second deliveries, late objects and stalled connections of a run, from its start."""
import json,sys,collections,glob
for run in sys.argv[1:]:
    d=glob.glob(run+"/*/")[0]; D=collections.defaultdict(dict); lat={}
    for l in open(d+"subscriber.log",errors="replace"):
        if l.startswith("MOQ_BENCH_DELIVERY "):
            j=json.loads(l.split(" ",1)[1]); D[j["monotonic_ns"]][j["connection"]]=j["objects"]
        elif l.startswith("MOQ_BENCH_LATENCY "):
            j=json.loads(l.split(" ",1)[1]); lat[j["monotonic_ns"]]=dict(map(tuple,j["buckets"]))
    m=json.load(open(d+"monitoring.json")); s=json.load(open(d+"monitoring-summary.json"))
    print("==",run.split("bf3-")[-1],"window keys",{k:v for k,v in m.items() if "start" in k or "end" in k or "window" in k})
    ts=sorted(D); t0=ts[0]; p=None
    for T in ts:
        if p:
            dt=(T-p)/1e9; d1=[D[T][c]-D[p].get(c,0) for c in D[T]]
            b={k:v-lat.get(p,{}).get(k,0) for k,v in lat.get(T,{}).items()}; n=sum(b.values()); 
            def q(x):
                a=0
                for k in sorted(b):
                    a+=b[k]
                    if a>=x*n: return round(k/1e6,1)
            print(f"  t={(T-t0)/1e9:5.1f} obj/s={sum(d1)/dt:7.0f} stalled={sum(x==0 for x in d1):4d} late>50ms={sum(v for k,v in b.items() if k>5e7):6d} p50={q(.5)} p99={q(.99)} p99.9={q(.999)} max={max((k for k,v in b.items() if v),default=0)/1e6:.0f}")
        p=T
