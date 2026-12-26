"""uplink.py FILE: 50 ms windows in which the relay card's port sent (and received) most."""
import json, sys
L=[json.loads(l) for l in open(sys.argv[1])]; c={n:i+1 for i,n in enumerate(L[0])}; R=L[1:]; out=[]
for i in range(0,len(R)-10,5):
    a,b=R[i],R[i+10]; f=lambda n:b[c[n]]-a[c[n]]
    out.append((f("tx_packets_phy"),(a[0]-R[0][0])/1e9,(b[0]-a[0])/1e6,f("tx_bytes_phy")/max(1,f("tx_packets_phy")),f("rx_packets_phy"),f("rx_bytes_phy")/max(1,f("rx_packets_phy"))))
for name,k in (("sent",0),("received",4)):
    print(f"  relay card, most {name}: "+"; ".join(f"{x[1]:.2f}s +{x[2]:.0f}ms tx {x[0]:,}x{x[3]:.0f}B rx {x[4]:,}x{x[5]:.0f}B" for x in sorted(out,key=lambda x:-x[k])[:4]))
