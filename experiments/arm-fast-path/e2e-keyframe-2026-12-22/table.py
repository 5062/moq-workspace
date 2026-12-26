"""One line per run and object kind. Usage: table.py <run>..."""
import json,glob,re,sys
for r in sys.argv[1:]:
    d=glob.glob(r+"/*/")
    try: m=json.load(open(d[0]+"monitoring-summary.json"))
    except (IndexError,OSError): print(r,"none"); continue
    o=m["total_objects_per_second"]; c=sum(t["mean_cpu_cores"] for t in m["threads"] if t["role"]=="relay" and "dpdk" not in t["name"])
    x=[l for l in open(d[0]+"relay.log",errors="replace") if "DPDK drops" in l]; g=[l.split("groups_short=")[1].split()[0] for l in re.sub(r"\x1b\[[0-9;]*m","",open(d[0]+"subscriber.log",errors="replace").read()).splitlines() if "groups_short=" in l][-1:]
    print(f"{r.split('bf3-')[-1][:-8]:20} obj/s {o:6.0f} cores {c:5.2f} us/copy {c/o*1e6:6.1f} drops {len(x)} short",*g)
    for L in m["latency"]: print(f"   {L['objects']:9} n={L['frames']:7}",*(f"{L[k]/1e6:8.2f}" for k in("p50_ns","p90_ns","p99_ns","p999_ns","max_ns")))
