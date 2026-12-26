"""threads.py NAME...: the relay's CPU by kind of thread, beside keyframe latency by half."""
import json, pathlib, re, sys
A=pathlib.Path("/home/USER/moq-workspace/artifacts")
for n in sys.argv[1:]:
    d=json.load(open(next((A/f"links-gate-{n}").rglob("monitoring-summary.json")))); g={}
    if n==sys.argv[1]: print("thread fields:", list(d["threads"][0]))
    for t in d["threads"]:
        name=re.sub(r"[\d:]+$","",str(t.get("name") or t.get("comm") or t.get("thread_name") or "?")); g.setdefault(name,[]).append(t["mean_cpu_cores"])
    k={r["connections"]:(r["p50_ns"]/1e6,r["p99_ns"]/1e6) for r in d["latency"] if r["objects"]=="keyframe"}; o={r["connections"]:(r["p50_ns"]/1e6,r["p99_ns"]/1e6) for r in d["latency"] if r["objects"]=="other"}
    print(f"{n:22}", " ".join(f"{h} kf {k[h][0]:.0f}/{k[h][1]:.0f} oth {o[h][0]:.0f}/{o[h][1]:.0f};" for h in ("even","odd")), "|", " ".join(f"{a} x{len(v)} sum {sum(v):.2f} max {max(v):.2f};" for a,v in sorted(g.items(),key=lambda x:-sum(x[1])) if sum(v)>.05))
