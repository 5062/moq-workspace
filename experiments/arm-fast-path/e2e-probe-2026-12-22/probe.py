import re,glob,json,statistics as st,sys
for v in sys.argv[1:]:
    d=glob.glob(f"e2e-probe-2026-12-22-bf3-{v}-notrace/*/")[0]
    keys={}
    for l in open(d+"relay.log",errors="replace"):
        if "PROBE" in l:
            for k,x in re.findall(r"([\w.]+)=(-?[\d.]+)",l.split("|")[0]): keys.setdefault(k,[]).append(float(x))
    print(v,{k:round(st.mean(x),3) for k,x in keys.items()})
    m=json.load(open(d+"monitoring-summary.json")); by={}
    for t in m["threads"]:
        if t["role"]=="relay": k=t["name"].rstrip("0123456789-"); by[k]=by.get(k,0)+t["mean_cpu_cores"]
    n=m["total_objects_per_second"]; L=m["latency"][0]
    print("   us/copy",{k:round(x/n*1e6,1) for k,x in by.items() if x>.01},"tokio+pool",round(sum(x for k,x in by.items() if k!="quinn-dpdk")/n*1e6,1),"objs/s",round(n),"sub p50,p99,p99.9,max",[round(L[k]/1e6,2) for k in("p50_ns","p99_ns","p999_ns","max_ns")],"objects",{x["objects"] for x in m["deliveries"]})
    print("   relay warnings",sum("WARN" in l or "ERROR" in l for l in open(d+"relay.log",errors="replace")))
