"""sample_sf.py SECONDS OUT: every 5 ms, what the relay's port sent and received, from its uplink port. No root."""
import ctypes, fcntl, json, socket, struct, subprocess, sys, time
dev = "p0"
names = [l.split(":")[0].strip() for l in subprocess.run(["ethtool","-S",dev],capture_output=True,text=True).stdout.splitlines()[1:]]
pick = [n for n in names if n in ("tx_packets_phy","tx_bytes_phy","rx_packets_phy","rx_bytes_phy")]; idx = [names.index(n) for n in pick]
s = socket.socket(); buf = ctypes.create_string_buffer(8 + 8*len(names)); req = struct.pack("16sP16x", dev.encode(), ctypes.addressof(buf))
out = open(sys.argv[2], "w"); out.write(json.dumps(pick) + "\n"); end = time.monotonic() + float(sys.argv[1]); nxt = time.monotonic()
while time.monotonic() < end:
    struct.pack_into("II", buf, 0, 0x1d, len(names)); fcntl.ioctl(s, 0x8946, req); st = struct.unpack_from(f"{len(names)}Q", buf, 8)
    out.write(json.dumps([time.monotonic_ns()] + [st[i] for i in idx]) + "\n"); nxt += .005; time.sleep(max(0, nxt - time.monotonic()))
