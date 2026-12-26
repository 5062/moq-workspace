"""Which once-a-second event slows the subscribers' acknowledgements: the monitor's sample, the client's report, or a group's start. Usage: phase.py <run>..."""
import sys,os; src=open(os.path.dirname(os.path.abspath(__file__))+"/wiretail.py").read().split("for run in sys.argv")[0]; exec(src)
for run in sys.argv[1:]:
    d=glob.glob(run+"/*/")[0]; t,s,p,z=load(run+"/wire.pcap"); H=open(run+"/host.txt").read(); off=t[0]-float(re.search(r"@@ start ([\d.]+)",H)[1])
    up=(p==4443); ports,inv=np.unique(s[up],return_inverse=True); pub=ports[np.bincount(inv,z[up]).argmax()]
    T=np.sort(t[up&(s==pub)&(z>300)]); first=T[np.r_[True,np.diff(T)>.012]][1:-1]
    td=np.sort(t[(s==4443)&(p!=pub)&(z>=100)]); ta=np.sort(t[up&(s!=pub)])
    # Acknowledged late: the median ack minus the median arrival of each object.
    lag=np.array([(np.median(ta[slice(*np.searchsorted(ta,(a,b)))])-np.median(td[slice(*np.searchsorted(td,(a,b)))]))*1e3 for a,b in zip(first,first[1:])]); x=first[:-1]-off
    S=np.unique([json.loads(l)["monotonic_ns"]/1e9 for f in glob.glob(d+"resources-*.jsonl") for l in open(f) if '"role": "subscriber"' in l])
    R=np.unique([json.loads(l.split(" ",1)[1])["monotonic_ns"]/1e9 for l in open(d+"subscriber.log",errors="replace") if l.startswith("MOQ_BENCH_LATENCY ")])
    bad=lag>5; print("==",run.split("22-")[-1],f"median ack lag {np.median(lag):.2f} ms, {bad.sum()} of {len(lag)} objects over 5 ms")
    pos=np.arange(len(lag))%30; m=[np.median(lag[pos==i]) for i in range(30)]; g=int(np.argmax(m)); print("  worst position in 30:",g,"median lag %.1f;"%m[g],"bad by position",{int(i):int((bad&(pos==i)).sum()) for i in range(30) if (bad&(pos==i)).sum()})
    for n,E in (("monitor sample",S),("client report",R)):
        E=E[(E>x[0])&(E<x[-1])]; i=np.searchsorted(x,E)-1; print(f"  {n}: {len(E)} in capture, phases",np.round(E%1,2)[:14],"lag of its object and the next two",np.round([np.median(lag[np.minimum(i+j,len(lag)-1)]) for j in (0,1,2)],1))
    print("  bad objects at",np.round(x[bad],2).tolist()[:40])
