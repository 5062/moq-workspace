"""Where the relay's threads ran and how long they waited for a CPU, from place.txt. Usage: place.py <run>..."""
import sys,re,collections
for run in sys.argv[1:]:
    X=open(run+"/place.txt").read(); A,E=(re.split(r"@@ \w+ ",X)[i] for i in (1,2)); dt=float(E.split()[0])-float(A.split()[0])
    P=lambda x:{m[1]:(re.sub(r"[-_]?\d+$","",m[2]),int(m[3]),int(m[4]),int(m[5]),m[6]) for m in re.finditer(r"^T (\d+) (\S+) (\d+) (\d+) (\d+) (\S+)$",x,re.M)}
    a,e=P(A),P(E); g=collections.defaultdict(lambda:[0,0,0,0,set()])
    for t in a:
        if t in e: v=g[e[t][0]]; v[0]+=1; v[1]+=e[t][1]-a[t][1]; v[2]+=e[t][2]-a[t][2]; v[3]+=e[t][3]-a[t][3]; v[4].add(e[t][4])
    print("==",run.split("bf3-")[-1])
    for k,v in sorted(g.items()):
        if v[1]/dt/1e9>.02 and "dpdk" not in k: print(f"   {k:16} x{v[0]} ran {v[1]/dt/1e9:5.2f} cores, waited {v[2]/dt/1e9:5.2f}, mean wait {v[2]/max(v[3],1)/1e3:6.1f} us over {v[3]/dt:7.0f} turns/s, on {sorted(v[4])[0]}{'...' if len(v[4])>1 else ''}")
    s=X.split("@@ start")[1].split("\n.\n"); n=len(s); share=both=0
    for x in s:
        c=collections.defaultdict(list)
        for m in re.finditer(r"^R (\d+) (\S+)",x,re.M): c[m[1]].append(m[2])
        r=[c_ for c_ in c.values() if any("receive" in y for y in c_)]; share+=any(len(y)>1 for y in r); both+=any("fanout" in " ".join(y) and "tokio" in " ".join(y) for y in c.values())
    print(f"   samples where the receive thread shared its CPU {share}/{n}, a pool thread shared with a tokio worker {both}/{n}")
