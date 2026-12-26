"""How long the relay takes to answer the publisher, for keyframes and for the other objects by their place in the group. Usage: reply.py <run>..."""
import sys,os
import numpy as np
exec(open("/home/USER/moq-workspace/artifacts/e2e-tail-2026-12-22-setup/wiretail.py").read().split("for run in sys.argv")[0])
f=lambda v:" ".join(f"{x:6.2f}" for x in np.percentile(v,(10,50,90,99,100))) if len(v) else "none"
for run in sys.argv[1:]:
    t,s,p,z=load(run+"/wire.pcap"); up=p==4443; ports,inv=np.unique(s[up],return_inverse=True); pub=ports[np.bincount(inv,z[up]).argmax()]
    m=up&(s==pub); r=(s==4443)&(p==pub); T,Z,RT=t[m],z[m],np.sort(t[r]); big=Z>300; TB,ZB=T[big],Z[big]; b=np.r_[0,np.flatnonzero(np.diff(TB)>.02)+1]; size=np.add.reduceat(ZB,b); st=TB[b]
    print("==",run.split("bf3-")[-1]); kf=np.flatnonzero(size>30000); first={}; burst=[]; n=[]
    for i,x in enumerate(st):
        k=np.searchsorted(kf,i,"right")-1
        if k<0: continue
        pos=i-kf[k]; j=np.searchsorted(RT,x); first.setdefault(min(pos,3),[]).append((RT[j]-x)*1e3 if j<len(RT) else 99); 
        if pos==0:
            w=(TB>=x)&(TB<x+.03); y=TB[w]; q=RT[(RT>x)&(RT<x+.03)]; e=q[0] if len(q) else x+1; burst.append(ZB[w][y<e].sum()/1e3); n.append(len(q))
            g=np.diff(np.r_[x,q[q<y.max()+.0002]]); first.setdefault("gap",[]).append(g.max()*1e3 if len(g) else 0)
    print("  first reply ms p10 p50 p90 p99 max: keyframe",f(first[0]),"| next object",f(first.get(1,[])),"| later objects",f(first[3])); print("  KB sent before the first reply",np.round(burst),"longest wait for a reply while sending",np.round(first["gap"],1))
