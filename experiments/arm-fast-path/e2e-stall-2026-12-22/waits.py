# Timeline of who runs and who waits on each core while the relay runs, from /proc only: per task and ~1 ms (relay)
# or ~5 ms (others) step, run time, run delay (waiting for a core) and core. Sleeps between steps to stay light.
# usage: waits.py OUT SECONDS
import os,sys,time,json
out,secs=sys.argv[1],float(sys.argv[2]); T=time.monotonic
def comm(p):
    try: return open(f'/proc/{p}/comm').read().strip()
    except OSError: return ''
t0=T(); relay=None
while not relay and T()<t0+900:
    relay=next((p for p in os.listdir('/proc') if p.isdigit() and comm(p)=='moq-relay'),None) or time.sleep(.2)
time.sleep(3); end=T()+secs; child=os.fork(); mine=child==0
os.sched_setaffinity(0,{0}); me={str(os.getpid()),str(os.getppid()),str(child),relay}
base=f'/proc/{relay}/task' if mine else '/proc'; w=open(out+('.relay' if mine else '.other'),'w')
known={}; n=0; last=0; step=.0007 if mine else .005; least=100000
while T()<end and os.path.exists(f'/proc/{relay}'):
    if T()-last>(.5 if mine else .1):
        last=T()
        try: ids=os.listdir(base)
        except OSError: break
        for p in ids:
            if p.isdigit() and p not in known and (mine or p not in me):
                try: known[p]=[open(f'{base}/{p}/comm').read().strip(),open(f'{base}/{p}/schedstat'),open(f'{base}/{p}/stat'),None]
                except OSError: known[p]=None
    for p,k in list(known.items()):
        if not k: continue
        try:
            k[1].seek(0); r,d,_=map(int,k[1].read().split()); now=T(); q=k[3]
            if not q: k[3]=(r,d,now)
            elif r-q[0]>=least or d-q[1]>=least:
                k[2].seek(0); w.write(json.dumps([round(now,5),k[0],int(p),int(k[2].read().rsplit(')',1)[1].split()[36]),round((r-q[0])/1e6,2),round((d-q[1])/1e6,2),round((now-q[2])*1e3,2)])+'\n'); k[3]=(r,d,now)
        except (OSError,ValueError): known[p]=None
    n+=1; time.sleep(step)
w.write(json.dumps(['loops',n])+'\n'); w.close()
if mine: os._exit(0)
os.waitpid(child,0)
