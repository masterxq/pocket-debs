# SPDX-License-Identifier: GPL-2.0-or-later
"""A modem for the tests: the QMI services on QRTR and the multiplexed data port, as a TUN device.

Everything runs in one thread per kind of socket; what the phone sends is kept for the tests."""
import fcntl
import os
import select
import socket
import struct
import threading
import time

WDS, WDA, DSD = 1, 26, 42
ETH_P_MAP = 0x00F9
CTRL_PORT = 0xFFFFFFFE


def tlv(kind, data):
    return struct.pack("<BH", kind, len(data)) + data


def u8(kind, value):
    return tlv(kind, bytes([value]))


def u32(kind, value):
    return tlv(kind, struct.pack("<I", value))


def parse(body):
    out, p = {}, 0
    while p + 3 <= len(body):
        kind, length = struct.unpack_from("<BH", body, p)
        out[kind] = body[p + 3:p + 3 + length]
        p += 3 + length
    return out


class Modem:
    def __init__(self, device="rmnet_ipa0"):
        self.lock = threading.Condition()
        self.requests = []          # (service, client, message, fields)
        self.packets = []           # (mux, packet) from the phone
        self.clients = {}           # address of a WDS client: {mux, reversed, family, reports}
        self.keys = {}              # mux: fields of the answer about keys
        self.multiplexed = True
        self.sockets = {}
        for service in (WDS, WDA, DSD):
            self.start_service(service)
        self.node = self.sockets[WDS].getsockname()[0]
        self.tun = os.open("/dev/net/tun", os.O_RDWR)
        fcntl.ioctl(self.tun, 0x400454CA, struct.pack("16sH22x", device.encode(), 0x0001))    # TUN, with the protocol in front
        threading.Thread(target=self.read_packets, daemon=True).start()

    # QMI

    def start_service(self, service):
        s = socket.socket(socket.AF_QIPCRTR, socket.SOCK_DGRAM)
        node, port = s.getsockname()
        self.sockets[service] = s
        s.sendto(struct.pack("<5I", 4, service, 1, node, port), (node, CTRL_PORT))
        threading.Thread(target=self.serve, args=(service, s), daemon=True).start()

    def stop_services(self):
        for service, s in list(self.sockets.items()):
            node, port = s.getsockname()
            s.sendto(struct.pack("<5I", 5, service, 1, node, port), (node, CTRL_PORT))
            del self.sockets[service]
        with self.lock:
            self.clients.clear()

    def serve(self, service, s):
        while True:
            select.select([s], [], [])          # QRTR keeps the socket locked in a blocking receive
            data, peer = s.recvfrom(65536)
            if peer[1] == CTRL_PORT:
                command = struct.unpack_from("<I", data)[0]
                if command == 6:        # a client is gone
                    with self.lock:
                        self.clients.pop(struct.unpack_from("<II", data, 4), None)
                continue
            _, transaction, message, _ = struct.unpack_from("<BHHH", data)
            fields = parse(data[7:])
            error, body = self.answer(service, peer, message, fields)
            result = tlv(2, struct.pack("<HH", 1 if error else 0, error))
            answer = result + body
            with self.lock:
                self.requests.append((service, peer, message, fields))
                self.lock.notify_all()
            s.sendto(struct.pack("<BHHH", 2, transaction, message, len(answer)) + answer, peer)

    def answer(self, service, peer, message, fields):
        with self.lock:
            if service == WDA:
                return 0, u32(0x12, 5 if self.multiplexed else 0)
            if service != WDS:
                return 0, b""
            client = self.clients.setdefault(peer, {})
            if message == 0xA2:
                client.update(mux=fields[0x11][0], reversed=fields.get(0x12) == b"\1", endpoint=fields.get(0x10))
            elif message == 0x4D:
                client["family"] = fields[1][0]
            elif message == 0x8D:
                client["reports"] = fields[1] == b"\1"
            elif message == 0x8F:
                keys = self.keys.get(client["mux"])
                return (0, keys) if keys else (15, b"")
        return 0, b""

    def client(self, mux, family):
        with self.lock:
            for peer, c in self.clients.items():
                if c.get("mux") == mux and c.get("family") == family and c.get("reports") and c.get("reversed"):
                    return peer
        return None

    def wait_client(self, mux, family, timeout=15):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            peer = self.client(mux, family)
            if peer:
                return peer
            time.sleep(0.05)
        raise AssertionError("no client of the phone for channel %d, IPv%d" % (mux, family))

    def indicate(self, service, peer, message, body):
        self.sockets[service].sendto(struct.pack("<BHHH", 4, 0, message, len(body)) + body, peer)

    def mark(self):
        with self.lock:
            return len(self.requests)

    def wait_request(self, service, message, since=0, timeout=15, match=lambda fields: True):
        end = time.monotonic() + timeout
        with self.lock:
            while True:
                for svc, peer, msg, fields in self.requests[since:]:
                    if svc == service and msg == message and match(fields):
                        return peer, fields
                left = end - time.monotonic()
                if left <= 0:
                    raise AssertionError("message 0x%02x of service %d did not come" % (message, service))
                self.lock.wait(left)

    def connection(self, mux, family, up, transaction, technology=0x8020, timeout=15):
        """Report a connection and return whether the phone has set it up."""
        peer = self.wait_client(mux, family)
        since = self.mark()
        body = u32(1, 1 if up else 0) + u32(2, transaction)
        if up:
            body += tlv(0x10, struct.pack("<H", technology))
        self.indicate(WDS, peer, 0x8E, body)
        if not up:
            return None
        _, fields = self.wait_request(WDS, 0x90, since, timeout, lambda f: f[2] == struct.pack("<I", transaction))
        return fields[1] == b"\1"

    # Data

    def read_packets(self):
        while True:
            data = os.read(self.tun, 65536)
            protocol = struct.unpack_from(">H", data, 2)[0]
            if protocol != ETH_P_MAP or data[4] & 0x80:
                continue
            pad, mux, length = data[4] & 0x3F, data[5], struct.unpack_from(">H", data, 6)[0]
            with self.lock:
                self.packets.append((mux, data[8:8 + length - pad]))
                self.lock.notify_all()

    def send(self, mux, packet):
        pad = -len(packet) % 4
        os.write(self.tun, struct.pack(">HHBBH", 0, ETH_P_MAP, pad, mux, len(packet) + pad) + packet + bytes(pad))

    def forget_packets(self):
        with self.lock:
            self.packets.clear()

    def wait_packet(self, mux, match, timeout=3):
        end = time.monotonic() + timeout
        with self.lock:
            while True:
                for m, packet in self.packets:
                    if m == mux and match(packet):
                        return packet
                left = end - time.monotonic()
                if left <= 0:
                    return None
                self.lock.wait(left)
