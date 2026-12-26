import json,sys,glob,re
from collections import defaultdict
for p in sorted(glob.glob('/home/USER/moq-workspace/artifacts/prepared-relay-2026-12-25/'+sys.argv[1]+'/*/monitoring-summary.json')):
    d=json.load(open(p)); g=defaultdict(float)
    for t in d['threads']:
        if t['role']!='relay': continue
        n=t['name']; k='pool' if n.startswith('moq-fanout') else 'poll' if n.startswith('quinn-dpdk') else 'rest'
        g[k]+=t['mean_cpu_cores']
    rate=d['total_objects_per_second']; l=next(x for x in d['latency'] if x['objects']=='all')
    us={k:v/rate*1e6 for k,v in g.items()}
    print(f"{p.split('/')[-3]:22} us/copy {us['pool']+us['rest']:5.1f} = pool {us['pool']:5.1f} + rest {us['rest']:5.1f}  rate {rate:8.0f}  p50 {l['p50_ns']/1e6:.2f} p90 {l['p90_ns']/1e6:.2f} p99 {l['p99_ns']/1e6:.2f} p99.9 {l['p999_ns']/1e6:.2f}")
    log=re.sub(r'\x1b\[[0-9;]*m','',open(p.rsplit('/',1)[0]+'/relay.log').read())
    for pat in ('DPDK drops','since the port started sealed','panicked','refused'):
        m=[l for l in log.splitlines() if pat in l]
        if m: print('   ',m[-1][28:260])
