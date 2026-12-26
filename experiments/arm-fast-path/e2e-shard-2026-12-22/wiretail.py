"""Relay-plus-network latency from a header capture beside the subscriber's own over the same seconds. Usage: wiretail.py <run>..."""
import sys,json,glob,re,collections
import numpy as np
Q=(50,90,99,99.9,100); pct=lambda v:" ".join(f"{x:7.2f}" for x in np.percentile(v,Q)) if len(v) else "none"
def load(path):
    raw=np.fromfile(path,np.uint8); magic=raw[:4].view("<u4")[0]; scale={0xa1b2c3d4:1e-6,0xa1b23c4d:1e-9}[int(magic)]; b=raw[24:]
    if len(b)%80==0 and (b.reshape(-1,80)[:,8:12].copy().view("<u4")==64).all(): r=b.reshape(-1,80)
    else:
        out=[]; i=0; m=memoryview(b); n=len(b)
        while i+16<=n:
            c=int.from_bytes(m[i+8:i+12],"little"); out.append(bytes(m[i:i+16+c]).ljust(80,b"\0")[:80]); i+=16+c
        r=np.frombuffer(b"".join(out),np.uint8).reshape(-1,80)
    r=r[(r[:,28]==8)&(r[:,29]==0)]
    t=r[:,:8].copy().view("<u4").astype(np.float64); be=lambda o:r[:,o].astype(np.int64)*256+r[:,o+1]
    return t[:,0]+t[:,1]*scale,be(50),be(52),be(54)-8   # time, source port, destination port, payload bytes
def hist(b,q):
    n=sum(b.values()); a=0
    for k in sorted(b):
        a+=b[k]
        if a>=q/100*n: return k/1e6
for run in sys.argv[1:]:
    d=glob.glob(run+"/*/")[0]; t,s,p,z=load(run+"/wire.pcap"); subs=int(re.search(r"-s(\d+)-",run+"-")[1])
    up=(p==4443); ports,inv=np.unique(s[up],return_inverse=True); by=np.bincount(inv,z[up]); pub=ports[by.argmax()]
    T=np.sort(t[up&(s==pub)&(z>300)]); first=T[np.r_[True,np.diff(T)>.012]]; first=first[1:-1]
    down=(s==4443)&(p!=pub)&(z>=100); td,pd,zd=t[down],p[down],z[down]; k=np.searchsorted(first,td,"right")-1; ok=(k>=0)&(k<len(first)-1); td,pd,zd,k=td[ok],pd[ok],zd[ok],k[ok]
    pu,pi=np.unique(pd,return_inverse=True); C=(len(first)-1,len(pu)); key=k*C[1]+pi
    got=np.bincount(key,zd,C[0]*C[1]).reshape(C); o=(td-first[k])*1e3
    last=np.full(C[0]*C[1],-1.); np.maximum.at(last,key,o); last=last.reshape(C); fst=np.full(C[0]*C[1],1e9); np.minimum.at(fst,key,o); fst=fst.reshape(C)
    full=got>=16384; lat=last[full]
    print("==",run.split("bf3-")[-1],f"objects {C[0]} copies {full.sum()} of {C[0]*subs}, over 20 KB {(got>20000).sum()}  (p50 p90 p99 p99.9 max, ms)")
    print("  wire, copy's last packet ",pct(lat)); print("  wire, copy's first packet",pct(fst[full])); print("  first to last packet      ",pct((last-fst)[full]))
    # The subscriber's own histogram, between its samples nearest the capture's ends.
    L={}
    for l in open(d+"subscriber.log",errors="replace"):
        if l.startswith("MOQ_BENCH_LATENCY "): j=json.loads(l.split(" ",1)[1]); L[j["monotonic_ns"]]=dict(map(tuple,j["buckets"]))
    H=open(run+"/host.txt").read(); a,e=(float(re.search(rf"@@ {x} ([\d.]+)",H)[1])*1e9 for x in ("start","end")); a=min(L,key=lambda x:abs(x-a)); e=min(L,key=lambda x:abs(x-e))
    b={k:v-L[a].get(k,0) for k,v in L[e].items()}; print("  subscriber, same seconds  "," ".join(f"{hist(b,q):7.2f}" for q in Q),f" n={sum(b.values())}")
    om=np.array([np.percentile(last[i][full[i]],99) if full[i].any() else np.nan for i in range(C[0])]); print("  each object's p99         ",pct(om[~np.isnan(om)]))
    cut=np.percentile(lat,99); slow=(last>cut)&full; po=np.sort(slow.sum(1))[::-1]; pc=np.sort(slow.sum(0))[::-1]
    print(f"  slowest 1% (> {cut:.1f} ms): top 5% of objects hold {po[:max(1,C[0]//20)].sum()/slow.sum():.0%}, top 5% of subscribers {pc[:len(pc)//20].sum()/slow.sum():.0%}")
    med=np.array([np.median(last[i::30][full[i::30]]) for i in range(30)]); g=med.argmax(); m=np.zeros(C[0],bool); m[g::30]=True
    print("  each group's slowest object",pct(last[m][full[m]])); print("  the other 29              ",pct(last[~m][full[~m]]))
    # Host counters over the capture.
    A,E=(re.split(r"@@ \w+ ",H)[i] for i in (1,2)); dt=float(E.split()[0])-float(A.split()[0])
    cpu=lambda x:{m[1]:np.array(m[2].split(),float) for m in re.finditer(r"^(cpu\d+) (.*)$",x,re.M)}; ca,ce=cpu(A),cpu(E); si=np.array([ce[c][6]-ca[c][6] for c in ca])/100/dt
    print(f"  host: softirq cores {si.sum():.2f}, busiest CPU {si.max():.0%}, CPUs over 5% {(si>.05).sum()};",end=" ")
    th=lambda x:{m[2]:(m[1],int(m[3]),int(m[4]),int(m[5])) for m in re.finditer(r"^thread (\w*) \d+ (\d+) \S+ (\d+) (\d+) (\d+)$",x,re.M)}; ta,te=th(A),th(E); w=[(te[i][1]-ta[i][1],te[i][2]-ta[i][2],te[i][3]-ta[i][3]) for i in ta if i in te]
    run_,wait,sl=(sum(x) for x in zip(*w)); print(f"bench threads ran {run_/1e9/dt:.1f} cores, waited for a CPU {wait/1e9/dt:.1f}, mean wait {wait/max(sl,1)/1e3:.0f} us over {sl} turns")
    soft=lambda x:sum(int(l.split()[1],16) for l in x.split("@softnet\n")[1].split("@udp")[0].splitlines()); udp=lambda x:[int(v) for v in re.findall(r"^Udp: (\d.*)$",x,re.M)[0].split()]
    print("  softnet drops",soft(E)-soft(A),"UDP receive errors",udp(E)[2]-udp(A)[2],"|",*re.findall(r"\d+ packets dropped by kernel",H))
