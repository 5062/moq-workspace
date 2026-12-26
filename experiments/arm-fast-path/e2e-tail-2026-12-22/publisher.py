"""How late the publisher's first packet of each object is against a steady 30 a second, and how long the object takes to leave. Usage: publisher.py <run>..."""
import sys; src=open(__file__.replace("publisher","wiretail")).read().split("for run in sys.argv")[0]; exec(src)
for run in sys.argv[1:]:
    t,s,p,z=load(run+"/wire.pcap"); up=(p==4443); ports,inv=np.unique(s[up],return_inverse=True); pub=ports[np.bincount(inv,z[up]).argmax()]
    T=np.sort(t[up&(s==pub)&(z>300)]); i=np.flatnonzero(np.r_[True,np.diff(T)>.012]); a=T[i][1:-1]; e=T[np.r_[i[1:]-1,len(T)-1]][1:-1]
    k=np.round((a-a[0])*30); r=(a-k/30)*1e3; r-=np.polyval(np.polyfit(k,r,1),k); r-=np.percentile(r,1)
    print("==",run.split("bf3-")[-1],"start late, ms",pct(r),"| object leaves over, ms",pct((e-a)*1e3))
