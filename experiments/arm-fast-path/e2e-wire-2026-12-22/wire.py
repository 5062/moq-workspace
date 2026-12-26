import sys,struct,bisect,collections,json
def pct(v,qs=(.01,.1,.5,.9,.99,.999,1)):
    v=sorted(v); return [round(v[min(len(v)-1,int(q*len(v)))],2) for q in qs]
f=open(sys.argv[1],'rb'); magic,=struct.unpack('<I',f.read(24)[:4]); scale={0xa1b2c3d4:1e-6,0xa1b23c4d:1e-9}[magic]
flows=collections.defaultdict(list); buf=f.read(); i=0; n=0; H=struct.Struct('<IIII'); P=struct.Struct('>HH')
while i+16<=len(buf):
    s,u,c,l=H.unpack_from(buf,i); i+=16
    if buf[i+12:i+14]==b'\x08\x00':
        sp,dp=P.unpack_from(buf,i+34); size=struct.unpack_from('>H',buf,i+38)[0]-8
        flows[(sp==4443, dp if sp==4443 else sp)].append((s+u*scale,size)); n+=1
    i+=c
print('packets',n,'flows',len(flows))
up={p:sum(z for _,z in v) for (d,p),v in flows.items() if not d}
pub=max(up,key=up.get); print('publisher port',pub,'bytes',up[pub],'next',sorted(up.values())[-2])
big=[(t,z) for t,z in flows[(False,pub)] if z>300]
bursts=[]
for t,z in big:
    if not bursts or t-bursts[-1][1]>.012: bursts.append([t,t,0])
    bursts[-1][1]=t; bursts[-1][2]+=z
bursts=[b for b in bursts if b[2]>=16000]
print('objects',len(bursts),'publish ms',pct([(b[1]-b[0])*1e3 for b in bursts]),'gap ms',pct([(b[0]-a[0])*1e3 for a,b in zip(bursts,bursts[1:])]))
bursts=bursts[35:-35]  # drop warm-up and cool-down
starts=[b[0] for b in bursts]; last={}; got=collections.Counter(); first={}; pk=0
for (down,port),v in flows.items():
    if not down or port==pub: continue
    for t,z in v:
        k=bisect.bisect_right(starts,t)-1
        if k<0 or t-starts[k]>.0333 or z<100: continue
        got[k,port]+=z; last[k,port]=max(t,last.get((k,port),0)); first[k,port]=min(t,first.get((k,port),9e18)); pk+=1
full=[x for x in got if got[x]>=16384]
print('copies',len(got),'full',len(full),'expected',len(bursts)*400,'extra>18KB',sum(got[x]>18000 for x in got))
lat=[(last[x]-starts[x[0]])*1e3 for x in full]
print('p1,10,50,90,99,99.9,max'); print('object start->copy last pkt',pct(lat)); print('object start->copy first pkt',pct([(first[x]-starts[x[0]])*1e3 for x in full])); print('copy first->last pkt',pct([(last[x]-first[x])*1e3 for x in full]))
h=collections.Counter(int(x*2)/2 for x in lat); print('hist',{k:round(100*v/len(lat),1) for k,v in sorted(h.items()) if v/len(lat)>.002})
print('object done (99% of copies)',pct([sorted(z)[int(.99*len(z))] for z in (lambda d:[d.setdefault(x[0],[]).append((last[x]-starts[x[0]])*1e3) for x in full] and d.values())({})]))
t0=starts[0]; per=(starts[-1]-t0)/(len(starts)-1); pos=[round((s-t0)/per)%30 for s in starts]
by=collections.defaultdict(list)
for x in full: by[pos[x[0]]].append((last[x]-starts[x[0]])*1e3)
start=max(by,key=lambda p:pct(by[p],(.5,))[0]); print('period ms',round(per*1e3,3),'slowest position by median taken as 0')
for p in range(30):
    print((p-start)%30,pct(by[p],(.5,.9,.99,1)),end=' ')
print()
rest=[v for p in by if p!=start for v in by[p]]
print('position 0',pct(by[start]),'others',pct(rest)); 
slow=collections.Counter(x[0] for x in full if (last[x]-starts[x[0]])*1e3>3); print('copies >3ms',sum(slow.values()),'by object:',[((pos[k]-start)%30,k,c) for k,c in slow.most_common(45)])
