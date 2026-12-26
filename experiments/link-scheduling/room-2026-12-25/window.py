"""window.py SECONDS: what the links sent and dropped and the card dropped, over SECONDS. No root."""
import json, re, subprocess, sys, time
def read():
    d = {"t": time.monotonic()}
    for l in ("even", "odd"):
        m = re.search(r"Sent (\d+) bytes (\d+) pkt \(dropped (\d+)", subprocess.run(["tc","-s","qdisc","show","dev",f"shape-{l}","root"],capture_output=True,text=True).stdout)
        d[l] = [int(x) for x in m.groups()] if m else None
    d["card"] = int(re.search(r"rx_out_of_buffer: (\d+)", subprocess.run(["ethtool","-S","ens2f0np0"],capture_output=True,text=True).stdout)[1])
    d["load"] = float(open("/proc/loadavg").read().split()[0]); return d
a = read(); time.sleep(float(sys.argv[1])); print(json.dumps([a, read()]))
