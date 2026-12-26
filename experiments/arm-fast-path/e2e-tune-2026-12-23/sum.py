"""One line per run: CPU, latency, wakeups and drops, grouped by shape and variant. Usage: sum.py <subscribers> <variant>..."""
import json,glob,re,sys
s=sys.argv[1]
for k in ("flat","kf"):
    print("==",k,s,"| CPU us | all p50 p99 p99.9 | first-of-group p50 p99 | other p50 p99 | receive, worker turns/s | drops")
    for v in sys.argv[2:]:
        for d in sorted(glob.glob(f"e2e-tune-2026-12-23-bf3-{v}-{k}-s{s}-?-notrace")):
            m=json.load(open(glob.glob(d+"/*/monitoring-summary.json")[0])); o=m["total_objects_per_second"]; c=sum(t["mean_cpu_cores"] for t in m["threads"] if t["role"]=="relay" and "dpdk" not in t["name"]); L={x["objects"]:x for x in m["latency"]}; g=lambda q,n:f"{L[q][n+'_ns']/1e6:6.1f}"
            X=open(d+"/place.txt").read(); A,E=(re.split(r"@@ \w+ ",X)[i] for i in (1,2)); dt=float(E.split()[0])-float(A.split()[0]); T=lambda x,n:sum(int(z) for z in re.findall(rf"^T \d+ {n}\S* \d+ \d+ (\d+) ",x,re.M))
            log=re.sub(r"\x1b\[[0-9;]*m","",open(glob.glob(d+"/*/relay.log")[0],errors="replace").read()); dr=max(map(int,re.findall(r"rx_inbox_full=(\d+)",log)),default=0)
            print(f"  {v:7}{d[-9]} {o/30/int(s):7.2%} {c/o*1e6:6.1f} | {L['all']['p50_ns']/1e6:5.2f} {g('all','p99')} {g('all','p999')} | {g('keyframe','p50')} {g('keyframe','p99')} | {L['other']['p50_ns']/1e6:5.2f} {g('other','p99')} | {(T(E,'quinn-receive')-T(A,'quinn-receive'))/dt:6.0f} {(T(E,'tokio')-T(A,'tokio'))/dt:6.0f} | {dr}")
