"""ackload.py NAME...: packets a second at the relay's card, mean and busiest 5-50 ms, and bytes each. The uplink's own packets are in 'received'."""
import json, sys
for n in sys.argv[1:]:
    L=[json.loads(l) for l in open(n+".p0")]; k={x:i+1 for i,x in enumerate(L[0])}; r=L[1:]; dt=(r[-1][0]-r[0][0])/1e9
    d=lambda a,b,c:(b[k[c]]-a[k[c]])
    rx=d(r[0],r[-1],"rx_packets_phy"); tx=d(r[0],r[-1],"tx_packets_phy"); w=10
    pk=max((d(a,b,"rx_packets_phy")/((b[0]-a[0])/1e9) for a,b in zip(r,r[w:])),default=0)
    print(f"{n:15} sent {tx/dt/1e3:5.0f}k/s received {rx/dt/1e3:5.0f}k/s ({d(r[0],r[-1],'rx_bytes_phy')/rx:.0f} B) busiest 50 ms {pk/1e3:5.0f}k/s; sent per received {tx/rx:.1f}")
