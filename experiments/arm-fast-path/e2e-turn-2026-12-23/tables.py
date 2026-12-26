"""The result tables of docs/arm-fast-path-results.md, from the runs. Usage: tables.py (in artifacts/)"""
import glob,json,statistics as st
R="e2e-recv-2026-12-23-bf3-w8"; T="e2e-turn-2026-12-23-bf3-"
def runs(pre,k,s):
    out=[]
    for f in sorted(glob.glob(f"{pre}-{k}-s{s}-[123]-notrace/*/monitoring-summary.json")):
        m=json.load(open(f)); c=sum(t["mean_cpu_cores"] for t in m["threads"] if t["role"]=="relay" and "dpdk" not in t["name"]); p=sum(t["mean_cpu_cores"] for t in m["threads"] if t["role"]=="relay" and "quinn-dpdk" in t["name"])
        d={"cores":c,"poll":p,"cpu":c/m["total_objects_per_second"]*1e6,"del":m["total_objects_per_second"]/30/s}
        for x in m["latency"]:
            for q in("p50","p99","p999"): d[x["objects"],q]=x[q+"_ns"]/1e6
        out.append(d)
    assert len(out)==3,(pre,k,s,len(out)); return out
f=lambda v:f"{v:.2f}" if v<3 else f"{v:.1f}" if v<100 else f"{v:.0f}"
def row(k,s,w,cols):
    b=runs(R if w==8 else T+"w12",k,s); a=runs(T+"fast8",k,s); m=lambda r,c:st.median(x[c] for x in r); cells=[]
    for c in cols: x,y=m(b,c),m(a,c); cells.append(f"{x:.0f} / {y:.0f}" if c=="cpu" else f"{f(x)} / {f(y)}")
    note=" ".join(f"{c if isinstance(c,str) else '-'.join(c)} {1-m(a,c)/m(b,c):.0%}{' OVERLAP' if max(x[c] for x in a)>=min(x[c] for x in b) else ''}" for c in cols)
    tot=1-(m(a,"cores")+m(a,"poll"))/(m(b,"cores")+m(b,"poll"))
    return f"| {s:,} | {w} | "+" | ".join(cells)+" |", f"{k} {s} vs {w}: {note} | with poller {tot:.0%} (poller {m(a,'poll'):.2f}) | delivered {min(x['del'] for x in a+b):.2%}"
for k,cols in(("flat",["cores","cpu",("all","p50"),("all","p99"),("all","p999")]),("kf",["cpu",("keyframe","p50"),("keyframe","p99"),("other","p50"),("other","p99")])):
    X=[row(k,s,w,cols) for s,w in ((100,8),(200,8),(400,8),(800,8),(1600,8),(1600,12)) if k=="flat" or s in(100,400,1600)]
    print("\n".join(x[0] for x in X)); print("\n".join(x[1] for x in X)); print()
