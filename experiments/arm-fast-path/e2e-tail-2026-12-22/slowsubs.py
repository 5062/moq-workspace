"""Which subscribers hold the slowest 1% on the wire, and whether the subscriber's lag grows with the arrivals. Usage: slowsubs.py <run>..."""
import sys; src=open(__file__.replace("slowsubs","wiretail")).read().split("for run in sys.argv")[0]; exec(src)
for run in sys.argv[1:]:
    t,s,p,z=load(run+"/wire.pcap"); up=(p==4443); ports,inv=np.unique(s[up],return_inverse=True); pub=ports[np.bincount(inv,z[up]).argmax()]
    T=np.sort(t[up&(s==pub)&(z>300)]); first=T[np.r_[True,np.diff(T)>.012]][1:-1]
    d=(s==4443)&(p!=pub)&(z>=100); td,pd,zd=t[d],p[d],z[d]; k=np.searchsorted(first,td,"right")-1; ok=(k>=0)&(k<len(first)-1); td,pd,zd,k=td[ok],pd[ok],zd[ok],k[ok]
    pu,pi=np.unique(pd,return_inverse=True); n=len(first)-1; key=k*len(pu)+pi; last=np.full(n*len(pu),0.); np.maximum.at(last,key,(td-first[k])*1e3); last=last.reshape(n,-1)
    med=np.median(last,0); r=np.bincount(pi)/n; order=np.argsort(-med); print("==",run.split("bf3-")[-1],"subscribers",len(pu))
    print("  subscribers' own medians, ms:",np.round(np.percentile(med,(1,10,50,90,95,97,98,99,100)),1)); sp=np.zeros(n*len(pu)); f=np.full(n*len(pu),1e9); np.minimum.at(f,key,(td-first[k])*1e3); split=(last-f.reshape(n,-1))>5
    ss=split.mean(0); print("  copies split by over 5 ms:",f"{split.mean():.2%}; subscribers with over half their copies split: {(ss>.5).sum()}, over 5%: {(ss>.05).sum()}")
    b=np.searchsorted(np.sort(td[:]),first); o=(td-first[k])*1e3; c=np.histogram(o,bins=np.arange(0,34,2),weights=zd)[0]/n/16800; print("  copies arriving per 2 ms after an object:",np.round(c).astype(int))
