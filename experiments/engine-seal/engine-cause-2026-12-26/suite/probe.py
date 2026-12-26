import re,sys
names='session,alloc,write,lockwait+seals,post,dequeue,hp,send(+drain),driverwait'.split(',')
names=['alloc+session','write','lock','post','dequeue','hp','send','driverwait','BUILD','handle_event','events*1000','polls*1000','polllock','lock+events','transmit','timer+app','-','-','-','-']
for r in ('engine','software'):
    log=re.sub(r'\x1b\[[0-9;]*m','',open(f'/home/USER/moq-workspace/artifacts/engine-seal-2026-12-25/{sys.argv[1]}-{r}/{r}-probe/relay.log').read())
    L=[l for l in log.splitlines() if 'PROBE' in l]
    def g(l): return [int(x) for x in re.findall(r'\d+',l.split('PROBE')[1])]
    a,b=g(L[-18]),g(L[-3]); d=[y-x for x,y in zip(a,b)]; copies=15*12000
    print(r,'rx/copy %.3f driver pkts/copy %.3f'%(d[0]/copies,d[1]/copies), {n:round(v/copies) for n,v in zip(names,d[2:])},'ns/copy')
