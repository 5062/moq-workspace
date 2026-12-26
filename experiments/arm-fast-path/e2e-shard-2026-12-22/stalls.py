"""For each object of a capture: when its copies arrived and when the subscribers' acknowledgements left; prints the worst. Usage: stalls.py <run>..."""
import sys,os; src=open(os.path.dirname(os.path.abspath(__file__))+"/wiretail.py").read().split("for run in sys.argv")[0]; exec(src)
for run in sys.argv[1:]:
    t,s,p,z=load(run+"/wire.pcap"); H=open(run+"/host.txt").read(); off=t[0]-float(re.search(r"@@ start ([\d.]+)",H)[1])
    up=(p==4443); ports,inv=np.unique(s[up],return_inverse=True); pub=ports[np.bincount(inv,z[up]).argmax()]
    T=np.sort(t[up&(s==pub)&(z>300)]); first=T[np.r_[True,np.diff(T)>.012]][1:-1]
    td=np.sort(t[(s==4443)&(p!=pub)&(z>=100)]); ta=np.sort(t[up&(s!=pub)])
    rows=[]
    for i,(a,b) in enumerate(zip(first,first[1:])):
        d=td[np.searchsorted(td,a):np.searchsorted(td,b)]-a; k=ta[np.searchsorted(ta,a):np.searchsorted(ta,b)]-a
        rows.append((a-off,len(d),np.percentile(d,99)*1e3,len(k),np.percentile(k,50)*1e3,np.percentile(k,99)*1e3,np.diff(np.r_[0,k]).max()*1e3))
    R=np.array(rows); m=np.median(R,0); print("==",run.split("22-")[-1],"median object: copies' p99 %.1f ms; acks %d, half by %.1f, 99%% by %.1f ms, longest silence %.1f"%(m[2],m[3],m[4],m[5],m[6]))
    for r in sorted(R[np.argsort(-(R[:,5]))[:8]].tolist()): print("   at %.2f packets %d p99 %.1f | acks %d half %.1f 99%% %.1f silence %.1f"%tuple(r))
