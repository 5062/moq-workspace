#!/usr/bin/env python3
"""Subscribers' addresses on another machine, for quic-open.sh: every datagram that comes to
IP, ports PORT to PORT + COUNT - 1, goes on to BACK_IP:BACK_PORT from the port it came to,
so the receiver can tell which address the sender used. Stops after 60 s without one.

Usage: reflect.py IP PORT COUNT BACK_IP BACK_PORT
"""
import selectors
import socket
import sys

ip, port, count, back = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), (sys.argv[4], int(sys.argv[5]))
ready, passed = selectors.DefaultSelector(), 0
for p in range(port, port + count):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    # An object's packets for one port come within a millisecond; the kernel caps the request
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 22)
    s.bind((ip, p))
    s.setblocking(False)
    ready.register(s, selectors.EVENT_READ)
print(f"listening on {ip}, ports {port} to {port + count - 1}", flush=True)
while events := ready.select(60):
    for key, _ in events:
        try:
            while True:
                key.fileobj.sendto(key.fileobj.recv(2048), back)
                passed += 1
        except BlockingIOError:
            pass
print(f"passed {passed} datagrams on to {back[0]}:{back[1]}")
