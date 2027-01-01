#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The tunnel to the operator is lost in a call over WLAN: nothing of the voice may go over the WLAN in the clear.

usage: wlan_loss.py <source of lisbon-ims with its build>        in the container of run.py, as root

lisbon-wlan runs as in its own tests (simulated modem), with a tunnel device and a WLAN that are made up. The test reads along
on the WLAN. All addresses are made up.
"""

import importlib.util
import os
import socket
import subprocess
import sys
import time

# Errors that are known and open: shown, and no reason to stop a change. An entry goes with the correction.
KNOWN = {"IPv6": "the socket is bound to the address of the tunnel, not to its device: the packets take the default route"}
TUNNEL, WLAN = "ims-wlan0", "wlan0"


def ip(*args):
    subprocess.run(["ip", *args], check=True)


def sniffer(device):
    s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(3))
    s.bind((device, 0))
    s.setblocking(False)
    return s


def voice(s, packets):
    """How many of the packets went over the device."""
    seen = 0
    while True:
        try:
            data = s.recv(4096)
        except BlockingIOError:
            return seen
        seen += any(p in data for p in packets)


def lost(wlan, v6):
    here, there, outer, gateway = (("2001:db8:5::2", "2001:db8:6::1", "2001:db8:1::2", "2001:db8:1::1") if v6 else
                                   ("10.77.0.2", "10.78.0.1", "192.0.2.2", "192.0.2.1"))
    bits, family = ("64", "-6") if v6 else ("24", "-4")
    ip("link", "add", WLAN, "type", "dummy")
    ip("link", "add", TUNNEL, "type", "dummy")
    for d, a in (WLAN, outer), (TUNNEL, here):
        ip("address", "add", a + "/" + bits, "dev", d, *(["nodad"] if v6 else []))
        ip("link", "set", d, "up")
    # everything else goes over the WLAN; what comes from the address of the tunnel, into the tunnel
    ip("neigh", "add", gateway, "lladdr", "02:00:00:00:00:01", "dev", WLAN)
    ip(family, "route", "add", "default", "via", gateway, "dev", WLAN)
    ip("neigh", "add", there, "lladdr", "02:00:00:00:00:02", "dev", TUNNEL)
    ip(family, "route", "add", there, "dev", TUNNEL, "table", "77")
    ip(family, "rule", "add", "from", here, "table", "77")
    try:
        with wlan.Phone() as p:
            p.imsa.read()
            air, tunnel = sniffer(WLAN), sniffer(TUNNEL)
            send = lambda n: p.filter(0x80, 0, (here, 40000), (there, 40002), wlan.struct.pack("<I", 45) + wlan.packet(n))
            p.filter(1, 0, (here, 40000), (there, 40002))
            p.imsa.read()
            packets = [wlan.packet(n) for n in range(20)]
            for n in range(5):
                send(n)
            time.sleep(0.3)
            if voice(tunnel, packets) != 5 or voice(air, packets):
                return "the voice does not go through the tunnel before its loss"
            ip(family, "rule", "del", "from", here, "table", "77")
            ip("link", "del", TUNNEL)
            for n in range(5, 15):
                send(n)
                time.sleep(0.02)
            time.sleep(0.3)
            n = voice(air, packets)
            return "%d of 10 voice packets in the clear on the WLAN" % n if n else None
    finally:
        ip("link", "del", WLAN)


def main():
    source = os.path.abspath(sys.argv[1])
    sys.argv[1:] = [source + "/build/lisbon-wlan", source + "/build/shim.so"]
    spec = importlib.util.spec_from_file_location("wlan", source + "/tests/service/wlan.py")
    wlan = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(wlan)
    wlan.current = "tunnel lost"
    ip("link", "set", "lo", "up")
    failed = 0
    for name, v6 in ("IPv4", False), ("IPv6", True):
        error = lost(wlan, v6)
        known = name in KNOWN
        failed += bool(error) and not known
        print("%-6s %s%s" % ("ok" if not error else "known" if known else "FAILED", name, ": " + error if error else
                             " (listed as known: take it out)" if known else ""))
    return 1 if failed or wlan.failures else 0


if __name__ == "__main__":
    sys.exit(main())
