"""Runs on the subscriber host: the subscriber's page faults and CPU time every 5 ms for 12 s, from 18 s after it starts. No root."""
import os,subprocess,time,json
def pids(): return [int(x) for x in subprocess.run(["pgrep","-x","moq-bench"],capture_output=True,text=True).stdout.split()]
end=time.time()+300
while len(pids())<2 and time.time()<end: time.sleep(.2)
time.sleep(18)
rss=lambda p:int(open(f"/proc/{p}/statm").read().split()[1])
p=max(pids(),key=rss); f=open(f"/proc/{p}/stat"); rows=[]; e=time.monotonic()+12
tlb=lambda:sum(map(int,[x for x in next(l for l in open("/proc/interrupts") if l.strip().startswith("TLB:")).split()[1:] if x.isdigit()]))
a=tlb()
while time.monotonic()<e:
    f.seek(0); v=f.read().rsplit(")",1)[1].split(); rows.append((time.monotonic(),int(v[7]),int(v[11]),int(v[12]),rss(p))); time.sleep(.005)
b=tlb(); dt=rows[-1][0]-rows[0][0]
print("faults/s %.0f, user %.1f and system %.1f cores, TLB shootdowns/s %.0f, RSS GB min %.2f max %.2f"%((rows[-1][1]-rows[0][1])/dt,(rows[-1][2]-rows[0][2])/100/dt,(rows[-1][3]-rows[0][3])/100/dt,(b-a)/dt,min(r[4] for r in rows)*4096/1e9,max(r[4] for r in rows)*4096/1e9))
d=sorted(((y[1]-x[1])/(y[0]-x[0]),round(x[0]%1,2)) for x,y in zip(rows,rows[1:]))[::-1][:12]; print("busiest 5 ms, faults/s and phase:",[(round(q/1e6,1),w) for q,w in d])
