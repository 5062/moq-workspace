# sample.py SECONDS: relay threads' CPU, switches and placement, and L3 traffic, on the card
import glob,os,sys,time,subprocess
T=float(sys.argv[1]); H='/sys/class/hwmon/hwmon4/'
pid=[p for p in os.listdir('/proc') if p.isdigit() and open(f'/proc/{p}/comm').read().startswith('moq-relay')][0] if True else 0
def th():
    o={}
    for t in glob.glob(f'/proc/{pid}/task/*'):
        c=open(t+'/comm').read().strip(); f=open(t+'/stat').read().rsplit(')',1)[1].split()
        st=dict(l.split(':',1) for l in open(t+'/status').read().splitlines() if ':' in l)
        sch=open(t+'/schedstat').read().split()
        o[t]=(c,int(f[11]),int(f[12]),int(st['voluntary_ctxt_switches']),int(st['nonvoluntary_ctxt_switches']),int(sch[0]),int(sch[1]),int(f[7]))
    return o
CN={}
for i in range(8):
    CN[f'llt{i}']=[('l3_rd',0),('l3_rd',1),('l3_wr',2),('l3_wr',3)]
    CN[f'llt_miss{i}']=[('miss_rd',0),('miss_wr',1)]
for i in range(2): CN[f'mss{i}']=[('ddr_tx',0),('ddr_rx',1)]
def hw(): return {(b,n,c):int(open(f'{H}{b}/counter{c}').read(),16) for b,l in CN.items() for n,c in l}
w=[]; a=th(); h=hw(); t0=time.monotonic(); tot={}
cpus={}
while time.monotonic()-t0<T:
    time.sleep(0.25)
    n=hw()
    for k in n: tot[k[1]]=tot.get(k[1],0)+((n[k]-h[k])&0xffffffff)
    h=n
    for t in a:
        if a[t][0].startswith('tokio'):
            try: c=int(open(t+'/stat').read().rsplit(')',1)[1].split()[36]); cpus[c]=cpus.get(c,0)+1
            except OSError: pass
dt=time.monotonic()-t0; b=th(); g={}
for t in a:
    if t not in b: continue
    n=a[t][0]; k='pool' if n.startswith('moq-fanout') else 'poll' if n.startswith('quinn-dpdk') else 'work'
    x=g.setdefault(k,[0]*7)
    for i in range(7): x[i]+=b[t][i+1]-a[t][i+1]
C=dt*float(sys.argv[2]) # copies
for k,x in sorted(g.items()): print(f"  {k}: us/copy {x[4]/C/1e3:.1f} (user {x[0]*1e4/C:.1f} sys {x[1]*1e4/C:.1f}) switches/copy vol {x[2]/C:.2f} invol {x[3]/C:.3f} runq-wait us/copy {x[5]/C/1e3:.2f} faults {x[6]/C:.3f}")
print('  hw per copy:',{k:round(v/C) for k,v in tot.items()})
print('  worker cpus:',dict(sorted(cpus.items())))
