import json,sys,glob,re
for r in sys.argv[1:]:
    d=glob.glob(r+"/*/")[0]; print("==",r[23:])
    for f in sorted(glob.glob(d+"resources-*.jsonl")):
        procs={}
        for l in open(f):
            j=json.loads(l)
            if "threads" in j: procs.setdefault((j["role"],j["pid"]),[]).append(j)
        for k,rows in procs.items():
            out=[]
            for a,b in zip(rows,rows[1:]):
                dt=(b["monotonic_ns"]-a["monotonic_ns"])/1e9; A={t["tid"]:t for t in a["threads"]}; g={};mx={}
                for t in b["threads"]:
                    if t["tid"] in A:
                        o=A[t["tid"]]; c=(t["user_ticks"]+t["system_ticks"]-o["user_ticks"]-o["system_ticks"])/100/dt
                        n=re.sub(r"[-\d]+$","",t["name"]); g[n]=g.get(n,0)+c; mx[n]=max(mx.get(n,0),c)
                out.append((g,mx))
            names={n for g,_ in out for n in g if max(x.get(n,0) for x,_ in out)>.05}
            for n in names: print("  ",k[0],n,"total/s",[round(g.get(n,0),1) for g,_ in out][::2],"busiest",round(max(m.get(n,0) for _,m in out),2))
    m=json.load(open(d+"monitoring-summary.json")); L=m["latency"][0]; print("   objs/s",round(m["total_objects_per_second"]),{k:round(v/1e6,2) for k,v in L.items() if k.endswith("_ns")})
    n=m["total_objects_per_second"]; c=sum(t["mean_cpu_cores"] for t in m["threads"] if t["role"]=="relay" and t["name"]!="quinn-dpdk"); print("   relay cores ex dpdk",round(c,2),"us/copy",round(c/n*1e6,1))
