import json,sys,collections,glob
d,pre=sys.argv[1],sys.argv[2]; rd=lambda s:[json.loads(l) for l in open(f'{d}/{pre}.{s}')]
R=rd('relay');O=rd('other');print('loops',R[-1],O[-1]);R=[r for r in R if r[0]!='loops'];O=[r for r in O if r[0]!='loops']
A=[r+['R'] for r in R]+[r+['O'] for r in O]; core=collections.defaultdict(list)
for r in A: core[r[3]].append(r)
print('seconds',round(R[-1][0]-R[0][0],1)); by=collections.defaultdict(list)
kind=lambda n:n.rstrip('0123456789-')
for r in R:
    if r[5]>=.5: by[kind(r[1])].append(r[5])
for n,v in by.items(): print(n,'waits >=.5 ms',len(v),'>=2',sum(x>=2 for x in v),'>=5',sum(x>=5 for x in v),'max',max(v))
ep=[]
for r in sorted((r for r in R if r[5]>=.5),key=lambda r:(r[2],r[0])):
    if ep and ep[-1]['i']==r[2] and r[0]-r[5]/1e3-ep[-1]['e']<.004: e=ep[-1]; e['e']=r[0]; e['w']+=r[5]; e['k']+=1; e['c'].add(r[3])
    else: ep.append(dict(i=r[2],n=r[1],c={r[3]},s=r[0]-r[5]/1e3,e=r[0],w=r[5],k=1))
cause=collections.Counter(); ms=collections.Counter()
ep=[e for e in ep if e['w']>=2]
def ran(e):
    c=collections.Counter()
    for k in e['c']:
        for r in core[k]:
            if r[2]!=e['i'] and r[0]-r[6]/1e3<e['e'] and r[0]>e['s']: c[r[1] if r[7]=='R' else '*'+r[1]]+=r[4]
    return c
for want in ('moq-fanout','tokio-rt-worker','quinn-dpdk'):
    print('--',want)
    for i,e in enumerate(sorted((e for e in ep if kind(e['n'])==want),key=lambda e:-e['w'])):
        t=ran(e).most_common(3); top=t[0][0] if t and t[0][1]>.3*e['w'] else 'unseen'; cause[want,kind(top)]+=1; ms[want,kind(top)]+=e['w']
        if i<14: print('  %.3f %-15s cpu %s waited %5.1f ms in %d turns over %5.1f; ran there (*=not relay): %s'%(e['s'],e['n'],sorted(e['c']),e['w'],e['k'],(e['e']-e['s'])*1e3,[(n,round(x,1)) for n,x in t]))
print('waits >=2 ms by what held the core: count, total ms'); [print('  ',k,n,round(ms[k])) for k,n in cause.most_common(20)]
