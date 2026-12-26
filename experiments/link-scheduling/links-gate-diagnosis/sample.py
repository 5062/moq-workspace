"""sample.py SECONDS OUT: every 5 ms, what the card received and dropped, what each ring and its
CPU processed, and how long that CPU's ksoftirqd ran and waited to run. No root."""
import ctypes, fcntl, json, re, socket, struct, subprocess, sys, time
dev = "ens2f0np0"
names = [l.split(":")[0].strip() for l in subprocess.run(["ethtool","-S",dev],capture_output=True,text=True).stdout.splitlines()[1:]]
rings = [i for i in range(256) if f"rx{i}_packets" in names]
pick = ["rx_vport_unicast_packets","rx_out_of_buffer","rx_vport_unicast_bytes","tx_vport_unicast_packets"] + [f"rx{i}_packets" for i in rings] + [f"rx{i}_bytes" for i in rings]
idx = [names.index(n) for n in pick]
bus = subprocess.run(["ethtool","-i",dev],capture_output=True,text=True).stdout.split("bus-info: ")[1].split()[0]
irq = {int(m[2]): int(m[1]) for m in re.finditer(r"^\s*(\d+):.*mlx5_comp(\d+)@pci:" + re.escape(bus), open("/proc/interrupts").read(), re.M)}
cpu = [int(open(f"/proc/irq/{irq[i]}/effective_affinity_list").read()) if i in irq else -1 for i in rings]
pids = {m[2]: m[1] for m in re.finditer(r"^\s*(\d+) ksoftirqd/(\d+)$", subprocess.run(["ps","-eo","pid,comm"],capture_output=True,text=True).stdout, re.M)}
sched = [open(f"/proc/{pids[str(c)]}/schedstat", "rb", buffering=0) if c >= 0 else None for c in cpu]
softnet = open("/proc/net/softnet_stat", "rb", buffering=0)
s = socket.socket(); buf = ctypes.create_string_buffer(8 + 8*len(names))
req = struct.pack("16sP16x", dev.encode(), ctypes.addressof(buf))
out = open(sys.argv[2], "wb"); out.write(json.dumps({"pick": pick, "cpu": cpu}).encode() + b"\n")
end = time.monotonic() + float(sys.argv[1]); nxt = time.monotonic()
while time.monotonic() < end:
    struct.pack_into("II", buf, 0, 0x1d, len(names)); t0 = time.monotonic_ns()
    fcntl.ioctl(s, 0x8946, req); t = (t0 + time.monotonic_ns()) // 2
    st = struct.unpack_from(f"{len(names)}Q", buf, 8)
    row = [t] + [st[i] for i in idx]
    softnet.seek(0); lines = softnet.read().split(b"\n")[:-1]
    sq = {int(f[12], 16) if len(f) > 12 else k: int(f[2], 16) for k, f in ((k, l.split()) for k, l in enumerate(lines))}
    row += [sq.get(c, 0) for c in cpu]
    row += [0] * (2*len(sched))
    base = len(row) - 2*len(sched)
    for k, f in enumerate(sched):
        if f is None: continue
        f.seek(0); a = f.read().split(); row[base+k] = int(a[0]); row[base+len(sched)+k] = int(a[1])
    out.write(struct.pack(f"{len(row)}Q", *row))
    nxt += .005; d = nxt - time.monotonic()
    if d > 0: time.sleep(d)
    else: nxt = time.monotonic()
