# SPDX-License-Identifier: GPL-2.0-or-later
"""The other side, in the network namespace of the access point: name server, gateway of the operator (IKE part), IMS server.

usage: remote.py <address...>    answers on the ports 53, 500, 4500 and 5060 with what it got; "big <n>" gets n bytes. A TCP connection
to port 5060 gets the size of the segments sent over it."""
import select
import socket
import sys

socks = {}
for address in sys.argv[1:]:
    family = socket.AF_INET6 if ":" in address else socket.AF_INET
    for port in (53, 500, 4500, 5060):
        s = socket.socket(family, socket.SOCK_DGRAM)
        if port == 4500:
            s.setsockopt(socket.IPPROTO_UDP, 100, 2)    # ESP in UDP goes to the kernel
        s.bind((address, port))
        socks[s] = port
    t = socket.socket(family, socket.SOCK_STREAM)
    t.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    t.bind((address, 5060))
    t.listen()
    socks[t] = 0
print("ready", flush=True)
while True:
    for s in select.select(list(socks), [], [])[0]:
        if not socks[s]:
            c = s.accept()[0]
            c.send(b"%d" % c.getsockopt(socket.IPPROTO_TCP, socket.TCP_MAXSEG))
            c.close()
            continue
        data, peer = s.recvfrom(65536)
        head = data[:4] if socks[s] == 4500 else b""
        rest = data[len(head):]
        if rest.startswith(b"big "):
            rest = b"B" * int(rest[4:])
        s.sendto(head + rest, peer)
