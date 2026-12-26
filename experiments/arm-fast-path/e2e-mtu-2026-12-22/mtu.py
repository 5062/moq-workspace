import re,glob,json,statistics as st,sys
def kv(l): return re.findall(r"([\w.]+)=(-?[\d.]+)",l)
import builtins
for v in sys.argv[1:]:
    ds=glob.glob(f"e2e-mtu-2026-12-22-bf3-{v}-notrace/*/")
    if not ds: print(v,"none"); continue
    d=ds[0]; print("==",v)
    log=open(d+"relay.log",errors="replace").read().splitlines()
    for tag in("PROBE ","DRIVER "):
        parts={}
        rows=[l for l in log if l.startswith(tag)]
        for l in rows:
            for i,p in enumerate(l.split("|")):
                for k,x in kv(p): parts.setdefault((i,k),[]).append(float(x))
        print("  ",tag,len(rows),{k:round(st.mean(x),3) for (i,k),x in parts.items() if i==0})
        for i,n in((1,"wait"),(2,"total/hold")): print("      ",n,{k:(round(st.median(x),2),round(max(x),1)) for (j,k),x in parts.items() if j==i})
    try: m=json.load(open(d+"monitoring-summary.json"))
    except Exception as e: print("   no summary",e); continue
    by={}
    for t in m["threads"]:
        if t["role"]=="relay": k=t["name"].rstrip("0123456789-"); by[k]=by.get(k,0)+t["mean_cpu_cores"]
    n=m["total_objects_per_second"]
    if n: print("   cores",{k:round(x,2) for k,x in by.items() if x>.01},"us/copy ex dpdk",round(sum(x for k,x in by.items() if k!="quinn-dpdk")/n*1e6,1),"objs/s",round(n))
    if m["latency"]: L=m["latency"][0]; print("   sub",[round(L[k]/1e6,2) for k in("p50_ns","p99_ns","p999_ns","max_ns")])
    c={}
    for x in m["deliveries"]: c[x["objects"]]=c.get(x["objects"],0)+1
    print("   objects:conns",dict(sorted(c.items())[:6]))
    dr=[l for l in log if "DPDK drops" in l]; print("   drops",re.sub(r"\x1b\[[0-9;]*m","",dr[-1])[:230] if dr else "none")
