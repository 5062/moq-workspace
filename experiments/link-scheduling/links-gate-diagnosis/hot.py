"""hot.py FILE...: for each drop episode, the rings that got the most packets, against a typical ring."""
import json, struct, sys
for p in sys.argv[1:]:
    f = open(p, "rb"); h = json.loads(f.readline()); n = len(h["cpu"]); base = next(i for i, x in enumerate(h["pick"]) if x == "rx0_packets"); w = 1 + len(h["pick"]) + 3*n; raw = f.read(); z = 8*w
    R = [struct.unpack_from(f"{w}Q", raw, i) for i in range(0, len(raw)-z+1, z)]
    D = lambda a, b, c: R[b][c] - R[a][c]
    bad = [i for i in range(1, len(R)) if D(i-1, i, 2) > 0]; ep = []
    for i in bad:
        if ep and i - ep[-1][1] <= 6: ep[-1][1] = i
        else: ep.append([i, i])
    print(p.split("/")[-1], len(ep), "episodes")
    for a, b in sorted(ep, key=lambda e: -D(e[0]-1, e[1], 2))[:10]:
        lo, hi = max(0, a-4), min(len(R)-1, b+4); r = sorted(((D(lo, hi, 1+base+i), i) for i in range(n)), reverse=True)
        extra = " ".join(f"{h['pick'][c]}={D(lo,hi,1+c):,}" for c in range(2, base) if D(lo,hi,1+c))
        print(f"  at {(R[a][0]-R[0][0])/1e9:5.2f} s, {(R[hi][0]-R[lo][0])/1e6:.0f} ms: arrived {D(lo,hi,1):,}, dropped {D(lo,hi,2):,}; top rings {r[:3]}, median {r[n//2][0]}, sum {sum(x for x,_ in r):,}; {extra}" + (f'; hot ring bytes a packet {D(lo,hi,1+base+n+r[0][1])/max(1,r[0][0]):.0f}' if 'rx0_bytes' in h['pick'] else ''))
