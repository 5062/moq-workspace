"""How the publisher's own keyframe goes out: its packets and the relay's replies to it, per keyframe. Usage: pubwire.py <run>..."""
import sys,os
import numpy as np
exec(open(os.path.join(os.path.dirname(os.path.abspath(__file__)),"../e2e-tail-2026-12-22-setup/wiretail.py")).read().split("for run in sys.argv")[0])
for run in sys.argv[1:]:
    t,s,p,z=load(run+"/wire.pcap"); up=p==4443; ports,inv=np.unique(s[up],return_inverse=True); pub=ports[np.bincount(inv,z[up]).argmax()]
    m=up&(s==pub); r=(s==4443)&(p==pub); T,Z,RT=t[m],z[m],t[r]; big=Z>300; TB,ZB=T[big],Z[big]; b=np.r_[0,np.flatnonzero(np.diff(TB)>.012)+1]; size=np.add.reduceat(ZB,b); sm=[]
    print("==",run.split("bf3-")[-1])
    for i,(x,n) in enumerate(zip(TB[b],size)):
        w=(TB>=x)&(TB<x+.012)
        if n>60000:
            y=(TB[w]-x)*1e3; k=np.cumsum(ZB[w])/1e3; a=(RT[(RT>x)&(RT<x+.012)]-x)*1e3
            steps=[f"{q:.1f}:{v:.0f}" for q,v in zip(y,k)]; print(f"  {n/1e3:.0f} KB in {len(y)} sends over {y.max():.1f} ms; time:KB",*steps[::max(1,len(steps)//12)],"| replies at",*(f"{v:.1f}" for v in a[:14]))
        else: sm.append((TB[w].max()-x)*1e3)
    print("  other objects' span ms p50 p99",np.round(np.percentile(sm,(50,99)),2))
