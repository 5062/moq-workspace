"""What the relay does while a keyframe arrives, from the probe's PUB and MS lines in the settled part of a run. Usage: pub.py <run>..."""
import sys,glob,re,bisect
def q(v,f=1e6): v=sorted(v); return " ".join(f"{v[min(len(v)-1,int(x*len(v)))]/f:7.2f}" for x in (.1,.5,.9,.99,1)) if v else "none"
for run in sys.argv[1:]:
    d=glob.glob(run+"/*/")[0]; P=[];M={}
    for l in open(d+"relay.log",errors="replace"):
        if m:=re.search(r"PUB (\d+) (\w+) (\d+)",l): P.append((int(m[1]),m[2],int(m[3])))
        elif m:=re.search(r"MS ([\d ]+)$",l.rstrip()): v=list(map(int,m[1].split())); M[v[0]]=v[1:]
    P.sort(); I=[p for p in P if p[1]=="in"]; G=[]   # objects: arrivals under 15 ms apart
    for p in I:
        if not G or p[0]-G[-1][-1][0]>15e6: G.append([])
        G[-1].append(p)
    t0=P[0][0]; G=[g for g in G if 15e9<g[0][0]-t0<33e9]; K=[g for g in G if len(g)>60]; S=[g for g in G if len(g)<=60]; pops=[p for p in P if p[1]=="pop"]; dr=[p for p in P if p[1]=="drive"]; pt=[p[0] for p in pops]; dt=[p[0] for p in dr]
    print("==",run.split("bf3-")[-1],len(K),"keyframes,",len(S),"others; ms at p10 p50 p90 p99 max")
    for name,X in (("keyframe",K),("others",S)):
        a=[];w=[];s=[];dep=[]
        for g in X:
            a.append(g[-1][0]-g[0][0]); dep+= [p[2] for p in g]
            i,j=bisect.bisect_left(pt,g[0][0]),bisect.bisect_left(pt,g[-1][0]+12e6)
            for p in pops[i:j]:
                w.append(p[2]); k=bisect.bisect_left(dt,p[0]); 
                if k<len(dt): s.append(dt[k]-p[0])
        print(f"  {name:8} arrives over",q(a),"| waits in the inbox",q(w),"| then for its driver",q(s),"| inbox depth",q(dep,1))
    print("  by ms after the keyframe's first packet: endpoint driver busy %, connection drivers' cores, their polls, streams finished, deepest inbox")
    for off in list(range(-3,12))+[15,20,30]:
        R=[M.get(int(g[0][0]//1e6)+off,[0]*6) for g in K]; n=len(R) or 1; print(f"   {off:3} {sum(r[0] for r in R)/n/1e4:5.0f}% {sum(r[2] for r in R)/n/1e6:6.1f} {sum(r[3] for r in R)/n:6.0f} {sum(r[4] for r in R)/n:6.0f} {sum(r[5] for r in R)/n:6.0f}")
