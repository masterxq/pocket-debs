# SPDX-License-Identifier: GPL-2.0-or-later
"""IP packets as the modem makes them"""
import ipaddress
import struct

TCP, UDP = 6, 17


def checksum(data):
    data += bytes(len(data) % 2)
    s = sum(struct.unpack(">%dH" % (len(data) // 2), data))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return ~s & 0xFFFF


def ip(source, destination, protocol, payload):
    a, b = ipaddress.ip_address(source), ipaddress.ip_address(destination)
    if a.version == 4:
        head = struct.pack(">BBHHHBBH4s4s", 0x45, 0, 20 + len(payload), 1, 0, 64, protocol, 0, a.packed, b.packed)
        return head[:10] + struct.pack(">H", checksum(head)) + head[12:] + payload
    return struct.pack(">IHBB16s16s", 6 << 28, len(payload), protocol, 64, a.packed, b.packed) + payload


def transport_checksum(source, destination, protocol, payload):
    a, b = ipaddress.ip_address(source), ipaddress.ip_address(destination)
    return checksum(a.packed + b.packed + struct.pack(">II", len(payload), protocol) + payload)


def udp(source, sport, destination, dport, data):
    head = struct.pack(">HHHH", sport, dport, 8 + len(data), 0)
    c = transport_checksum(source, destination, UDP, head + data) or 0xFFFF
    return ip(source, destination, UDP, head[:6] + struct.pack(">H", c) + data)


def tcp(source, sport, destination, dport, sequence, acknowledge=0, mss=0):
    """With mss the first packet of a connection, without the answer to the second"""
    option = struct.pack(">BBH", 2, 4, mss) if mss else b""
    head = struct.pack(">HHIIBBHHH", sport, dport, sequence, acknowledge, (20 + len(option)) << 2, 2 if mss else 16, 60000,
                       0, 0) + option
    c = transport_checksum(source, destination, TCP, head)
    return ip(source, destination, TCP, head[:16] + struct.pack(">H", c) + head[18:])


class Packet:
    """What is needed of a received one. good: the checksums are right (of the first fragment only that of IPv4)"""

    def __init__(self, data):
        self.version = data[0] >> 4
        self.more = self.offset = 0
        if self.version == 4:
            n = (data[0] & 15) * 4
            self.protocol, a, b = data[9], data[12:16], data[16:20]
            frag = struct.unpack_from(">H", data, 6)[0]
            self.more, self.offset = frag >> 13 & 1, (frag & 0x1FFF) * 8
            self.good = checksum(data[:n]) == 0
            data = data[:struct.unpack_from(">H", data, 2)[0]]
        else:
            n = 40
            self.protocol, a, b = data[6], data[8:24], data[24:40]
            self.good = True
            if self.protocol == 44:
                self.protocol = data[40]
                frag = struct.unpack_from(">H", data, 42)[0]
                self.more, self.offset = frag & 1, frag & 0xFFF8
                n = 48
        self.source, self.destination = str(ipaddress.ip_address(a)), str(ipaddress.ip_address(b))
        self.payload = data[n:]
        self.sport = self.dport = 0
        self.data = self.payload
        if self.offset == 0 and self.protocol in (TCP, UDP):
            self.sport, self.dport = struct.unpack_from(">HH", self.payload)
            if self.protocol == UDP:
                self.data = self.payload[8:]
            if not self.more:
                self.good &= transport_checksum(self.source, self.destination, self.protocol, self.payload) == 0

    def mss(self):
        return struct.unpack_from(">H", self.payload, 22)[0] if self.payload[20:22] == b"\2\4" else None

    def sequence(self):
        return struct.unpack_from(">I", self.payload, 4)[0]

    def text(self):
        return self.payload[(self.payload[12] >> 4) * 4:]
