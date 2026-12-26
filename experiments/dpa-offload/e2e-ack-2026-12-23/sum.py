"""Per run: packets each way per copy, relay CPU per copy by thread group, latency. Usage: sum.py (in artifacts/)"""
import glob,json,re
for k,s,v in (("flat",1600,"fast"),("flat",400,"fast"),("kf",1600,"fast"),("flat",1600,"w8")):
    print(f"== {k} {s} {v} | delivered | packets/copy in, out | CPU us/copy: all, tokio, pool | p50 p99 | keyframe p50 p99 | inbox drops")
    for t in ("off","9","1000"):
        for d in sorted(glob.glob(f"e2e-ack-2026-12-23-bf3-{v}-ack{t}-{k}-s{s}-?-notrace")):
            m=json.load(open(glob.glob(d+"/*/monitoring-summary.json")[0])); o=m["total_objects_per_second"]
            c=lambda f:sum(x["mean_cpu_cores"] for x in m["threads"] if x["role"]=="relay" and f(x["name"]))/o*1e6
            L={x["objects"]:x for x in m["latency"]}; a=[list(map(float,l.split())) for l in open(d+"/acks.txt") if len(l.split())>3]; dt=a[1][0]-a[0][0]
            log=re.sub(r"\x1b\[[0-9;]*m","",open(glob.glob(d+"/*/relay.log")[0],errors="replace").read()); dr=max(map(int,re.findall(r"rx_inbox_full=(\d+)",log)),default=0)
            q=lambda n,p:L[n][p+"_ns"]/1e6
            print(f"  {t:>4} {d.split('-')[-2]} {o/30/s:7.2%} | {(a[1][1]-a[0][1])/dt/o:5.2f} {(a[1][2]-a[0][2])/dt/o:6.2f} | {c(lambda n:'dpdk' not in n):6.1f} {c(lambda n:'tokio' in n):6.1f} {c(lambda n:'fanout' in n):6.1f} | {q('all','p50'):5.2f} {q('all','p99'):5.1f} | {q('keyframe','p50'):5.1f} {q('keyframe','p99'):5.1f} | {dr}")
