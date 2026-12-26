import re,sys,glob
for p in sorted(glob.glob('/home/USER/moq-workspace/artifacts/engine-cause-2026-12-26/'+sys.argv[1]+'/*/relay.log')):
    L=[[int(x) for x in re.findall(r'\d+',l.split('CAUSE')[1])] for l in open(p) if 'CAUSE' in l]
    d=[b-a for a,b in zip(L[-17],L[-3])]; C=14*12000; P=d[0]
    f=lambda i,n: d[i]/n if n else 0
    print(f"{p.split('/')[-3]:12} polls/copy {P/C:.2f} lock {f(1,P):.0f} compute {f(2,P):.0f} touch/line {f(3,d[4]):.1f} (lines {f(4,P):.0f}) contended {f(5,P):.4f} pool-active {f(6,P):.2f} | rest ns "+' '.join(f"{k}:{f(16+i,d[20+i]):.0f}x{d[20+i]/P:.2f}" for i,k in enumerate(['0','1-3','4-6','7+']))+' | since send us '+' '.join(f"<{k}:{f(8+i,P):.2f}" for i,k in enumerate([20,50,100,200,500,1000,'inf'])))
