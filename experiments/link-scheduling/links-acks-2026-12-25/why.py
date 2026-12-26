"""why.py OUTPUT...: one line per run of the crossed set, from diag.sh's output."""
import re, sys
for f in sys.argv[1:]:
    for b in re.split(r"(?m)^=== ", open(f).read())[1:]:
        n = b.split(":")[0]; row = [f"{n:15}"]
        for h in ("even", "odd"):
            for o in ("keyframe", "other"):
                m = re.search(rf"{h} +{o} +(\d+) p50 +([\d.]+) +p99 +([\d.]+)", b); row.append(f"{h[0]}-{o[:2]} {float(m[2]):5.0f}/{float(m[3]):4.0f}" if m else f"{h[0]}-{o[:2]} -")
            m = re.search(rf"shape-{h}: link sent (\d+), dropped (\d+)", b); row.append(f"drop {100*int(m[2])/(int(m[1])+int(m[2])):.2f}%" if m else "")
        m = re.search(r"relay ([\d.]+) cores, (\d+)", b); row.append(f"cores {m[1]} obj/s {m[2]}" if m else "")
        m = re.search(r"rx_inbox_full=(\d+) rx_missed=(\d+)", b); row.append(f"inbox {int(m[1])//1000}k missed {int(m[2])//1000}k" if m else "")
        m = re.search(r"NIC receive drops (\d+)", b); row.append(f"nic {m[1]}" if m else "running"); print(" | ".join(row))
