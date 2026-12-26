# Time in which at least 14 of the relay's 17 busy threads (16 + poller) were running at once, in 1 ms bins, joined into episodes of >=4 ms.
import json,sys,collections
for v in sys.argv[1:]:
    b=collections.defaultdict(lambda:collections.Counter()); lo=9e18
    for l in open(f'e2e-stall-2026-12-22-bf3-{v}-notrace/waits-{v}.relay'):
        r=json.loads(l)
        if r[0]=='loops': continue
        t1=r[0]*1e3; t0=t1-r[6]; f=r[4]/max(r[6],.01)
        for k in range(int(t0),int(t1)+1): b[k][r[2]]+=f*max(0,min(t1,k+1)-max(t0,k))
    # a core that a waiter shares still counts through its other thread, so count running time summed over threads
    full=sorted(k for k,c in b.items() if sum(min(x,1) for x in c.values())>=12)
    ep=[]
    for k in full:
        if ep and k-ep[-1][1]<=2: ep[-1][1]=k
        else: ep.append([k,k])
    ep=[(e-s+1) for s,e in ep]; long=sorted((e for e in ep if e>=4),reverse=True)
    print(v,'ms with >=12 cores of relay work:',len(full),'| episodes >=4 ms:',len(long),'total',sum(long),'ms, longest',long[:8])
