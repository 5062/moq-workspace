"""drops.py FILE: when and where the card dropped, and what the rings did then."""
import json, struct, sys
import statistics as st
f = open(sys.argv[1], "rb"); h = json.loads(f.readline()); n = len(h["cpu"]); P = h['pick']; m = len(P); w = 1 + m + 3*n; r0 = P.index('rx0_packets'); raw = f.read(); size = 8*w
rows = [struct.unpack_from(f"{w}Q", raw, i) for i in range(0, len(raw) - size + 1, size)]
d = [(b[0]-a[0], [y-x for x, y in zip(a[1:], b[1:])], b[0]) for a, b in zip(rows, rows[1:])]
ms = lambda x: x[0]/1e6
tot = [sum(x[1][i] for x in d) for i in range(w-1)]
sec = (rows[-1][0]-rows[0][0])/1e9
print(f"{sys.argv[1].split('/')[-1]}: {len(d)} samples, median gap {st.median(map(ms,d)):.1f} ms; arrived {tot[0]/sec:,.0f}/s, dropped {tot[1]:,} ({100*tot[1]/max(1,tot[0]):.2f}%)")
arr = sorted(x[1][0]/ms(x) for x in d)
print(f"  arrivals per ms: median {st.median(arr):,.0f}, p99 {arr[len(arr)*99//100]:,.0f}, most {arr[-1]:,.0f}")
q = [x[1][r0+i]/ms(x) for x in d for i in range(n)]
print(f"  busiest ring in any sample: {max(q):,.0f} packets/ms; squeezed {sum(tot[m:m+n]):,}; ksoftirqd ran {sum(tot[m+n:m+2*n])/1e9:.2f} s, waited {sum(tot[m+2*n:m+3*n])/1e9:.2f} s")
bad = [i for i, x in enumerate(d) if x[1][1] > 0]
if not bad: sys.exit()
ep = []
for i in bad:
    if ep and i - ep[-1][1] <= 2: ep[-1][1] = i
    else: ep.append([i, i])
print(f"  {len(ep)} drop episodes; length ms median {st.median(sum(ms(d[k]) for k in range(a,b+1)) for a,b in ep):.0f}")
