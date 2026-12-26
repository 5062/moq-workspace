"""What keyframe copies wait for, from the relay probe's KF lines in the settled part of a run. Usage: kf.py <run>..."""
import sys,glob,re
import statistics as st
def q(v,f=1e6): 
    v=sorted(v); return " ".join(f"{v[min(len(v)-1,int(x*len(v)))]/f:8.2f}" for x in (.1,.5,.9,.99,1))
for run in sys.argv[1:]:
    d=glob.glob(run+"/*/")[0]; R=[]
    for l in open(d+"relay.log",errors="replace"):
        m=re.search(r"KF (\S+) ([\d ]+)$",l.rstrip()); 
        if m: R.append((m[1],*map(int,m[2].split())))
    R.sort(key=lambda r:r[1]); G=[]
    for r in R:
        if not G or r[1]-G[-1][-1][1]>3e8: G.append([])
        G[-1].append(r)
    G=G[15:-2]; subs=int(re.search(r"-s(\d+)-",run+"-")[1]); C=[(g[0][1],r) for g in G for r in g]
    print("==",run.split("bf3-")[-1],f"{len(G)} keyframes, {len(C)} copies of {len(G)*subs} went through the pool; ms at p10 p50 p90 p99 max")
    print("  waits for its turn on the thread ",q([r[1]-a for a,r in C])); print("  waits for the connection lock    ",q([r[2]-r[1] for _,r in C])); print("  the call itself                  ",q([r[3]-r[2] for _,r in C]))
    print("  call's return -> last byte sent  ",q([r[4]-r[3] for _,r in C])); print("  keyframe ready -> last byte sent ",q([r[4]-a for a,r in C]))
    print("  KB: size",q([r[5] for _,r in C],1e3)); print("      taken by the stream",q([r[6] for _,r in C],1e3)); print("      sent by the pool   ",q([r[7] for _,r in C],1e3)); print("      congestion window  ",q([r[8] for _,r in C],1e3)); print("      already in flight  ",q([r[9] for _,r in C],1e3))
    print("  RTT estimate ms",q([r[10] for _,r in C])," driver rounds to finish",q([r[11] for _,r in C],1))
    f=[r for _,r in C if r[4]==r[3] or r[11]==0]; print(f"  sent whole by the pool: {len(f)/len(C):.1%}"); s=[max(r[3] for r in g if r[0]==t)-g[0][1] for g in G for t in {r[0] for r in g}]; print("  a thread's last call ends at     ",q(s))
