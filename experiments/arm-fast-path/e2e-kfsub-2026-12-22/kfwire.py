"""When each keyframe copy finished arriving in the subscriber host's kernel, beside what the subscriber itself timed in the same seconds.
Usage: kfwire.py <run>... ; offsets are from the publisher's first packet of the keyframe, seen in the same capture."""
import sys,json,glob,re,importlib.util,os
import numpy as np
src=open(os.path.join(os.path.dirname(os.path.abspath(__file__)),"../e2e-tail-2026-12-22-setup/wiretail.py")).read().split("for run in sys.argv")[0]; exec(src)
WHOLE=129_000  # QUIC payload of a whole keyframe copy is 129,580 bytes
for run in sys.argv[1:]:
    d=glob.glob(run+"/*/")[0]; t,s,p,z=load(run+"/wire.pcap"); subs=int(re.search(r"-s(\d+)-",run+"-")[1])
    up=p==4443; ports,inv=np.unique(s[up],return_inverse=True); pub=ports[np.bincount(inv,z[up]).argmax()]
    m=up&(s==pub)&(z>300); T,Z=t[m],z[m]; o=np.argsort(T,kind="stable"); T,Z=T[o],Z[o]
    b=np.r_[0,np.flatnonzero(np.diff(T)>.012)+1]; size=np.add.reduceat(Z,b); kf=T[b][size>30000]; big=Z>=0; cz=np.r_[0,np.cumsum(Z)]
    def last(x):  # the publisher's packet that brings its keyframe to 129,000 bytes
        i=np.searchsorted(T,x); return T[min(len(T)-1,np.searchsorted(cz,cz[i]+WHOLE)-1)]
    kf=kf[(kf>t[0]+.05)&(kf<t[-1]-.4)]; end=np.array([last(x) for x in kf]); up_ms=(end-kf)*1e3; S=[]
    down=(s==4443)&(p!=pub); td,pd,zd=t[down],p[down],z[down]; o=np.argsort(td,kind="stable"); td,pd,zd=td[o],pd[o],zd[o]
    F=[];L=[];rate=[];miss=0;span=[]
    for x,e0 in zip(kf,end):
        a,e=np.searchsorted(td,[x,x+.35]); q=pd[a:e]; o=np.argsort(q,kind="stable"); q=q[o]; tt=td[a:e][o]; c=np.cumsum(zd[a:e][o]); st=np.r_[0,np.flatnonzero(np.diff(q))+1]; base=np.r_[0,c[st[1:]-1]]; grp=np.repeat(np.arange(len(st)),np.diff(np.r_[st,len(q)])); cum=c-base[grp]
        big=np.flatnonzero(cum>=5000); f=big[np.r_[True,np.diff(grp[big])>0]]; w=np.flatnonzero(cum>=WHOLE); w=w[np.r_[True,np.diff(grp[w])>0]]
        l=(tt[w]-x)*1e3; F.append((tt[f]-x)*1e3); L.append(l); S.append(l-(e0-x)*1e3); miss+=subs-len(w); span.append(l.max())
        y=(td[a:e]-x)*1e3; by=np.bincount(y.astype(int),zd[a:e]); rate.append(by[:120])
    P=lambda v:" ".join(f"{x:7.2f}" for x in np.percentile(v,(10,50,90,99,100)))
    print("==",run.split("bf3-")[-1],f"{len(kf)} keyframes, {miss} copies not whole within 350 ms; ms at p10 p50 p90 p99 max")
    print("  publisher takes to send its own   ",P(up_ms)); print("  copy starts arriving in the kernel",P(np.concatenate(F))); print("  copy whole in the kernel          ",P(np.concatenate(L)))
    print("  the same, from publisher's last   ",P(np.concatenate(S)))
    Lg={}
    for l in open(d+"subscriber.log",errors="replace"):
        if l.startswith("MOQ_BENCH_LATENCY "): j=json.loads(l.split(" ",1)[1]); Lg[j["monotonic_ns"]]={r[0]:r[2] for r in j["buckets"]}
    H=open(run+"/host.txt").read(); a,e=(float(re.search(rf"@@ {x} ([\d.]+)",H)[1])*1e9 for x in ("start","end")); a=min(Lg,key=lambda x:abs(x-a)); e=min(Lg,key=lambda x:abs(x-e)); B={k:v-Lg[a].get(k,0) for k,v in Lg[e].items()}
    print("  subscriber has it, same seconds   "," ".join(f"{hist(B,q):7.2f}" for q in (10,50,90,99,100)))
    r=np.mean([np.pad(x,(0,120-len(x))) for x in rate],0)*8/1e6; print("  Gb/s into the kernel, 5 ms steps  "," ".join(f"{r[i:i+5].mean():.0f}" for i in range(0,100,5)))
    A,E=(re.split(r"@@ \w+ ",H)[i] for i in (1,2)); dt=float(E.split()[0])-float(A.split()[0])
    cpu=lambda x:{m[1]:np.array(m[2].split(),float) for m in re.finditer(r"^(cpu\d+) (.*)$",x,re.M)}; ca,ce=cpu(A),cpu(E); si=np.sort([(ce[c][6]-ca[c][6])/100/dt for c in ca])[::-1]
    print(f"  host: softirq cores {si.sum():.2f}, busiest CPUs {' '.join(f'{x:.0%}' for x in si[:4])}, over 5% {(si>.05).sum()}")
    C=[list(map(float,l.split())) for l in open(run+"/counters.txt") if len(l.split())==4]; print("  no-buffer drops over the run",int(C[-1][2]-C[0][2]))
