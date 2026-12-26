"""Packets the subscriber host's card dropped for want of a receive buffer, per second of each run. Reads counters-*.txt."""
import glob,os
for f in sorted(glob.glob(os.path.dirname(os.path.abspath(__file__))+"/counters-*.txt")):
    R=[list(map(float,l.split())) for l in open(f) if len(l.split())==4]; D=[(b[1]-a[1],b[2]-a[2],b[3]-a[3],b[0]-a[0]) for a,b in zip(R,R[1:])]
    busy=[d for d in D if d[0]>.3*max(x[0] for x in D)]
    print(f.split("counters-")[1],"busy s",len(busy),"pkts/s",round(sum(d[0] for d in busy)/sum(d[3] for d in busy)),"no-buffer drops: seconds",sum(d[1]>0 for d in busy),"total",int(sum(d[1] for d in busy)),"by second",[int(d[1]) for d in busy],"socket drops",int(sum(d[2] for d in busy)))
