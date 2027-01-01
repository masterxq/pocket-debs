#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests for the registration at IMS with the plugin mtk-eccci: bearer, net device, SIM card and the channel to imsd.

usage: run.py <build directory of ../calls/build.sh> [--imsd <imsd> --bench <bench.py of imsd>] [-v] [-j N] [--keep DIR]
              [scenario...]

Runs as root and makes network namespaces, so run it in a virtual machine: the kernel loads modules for tun and ESP.

The modem with two SIMs is the one of ../bearers/ims.py. New here: an AT channel for the card of each SIM, and net devices.
ccmni<n> are tun devices of the type the driver of the phone has (raw IP); the other end answers router solicitations and
carries packets to the P-CSCFs in a namespace of their own. The scenarios real_* use the real imsd and the network of its own
test bench, with the IPsec of the kernel. In the others Service stands in for imsd, for what it never does by itself.
The calls over IMS are in over_ims.py, Wi-Fi calling in over_wlan.py.
All identities, keys and addresses are invented.
"""

import argparse
import concurrent.futures
import contextlib
import fcntl
import importlib.util
import os
import re
import select
import signal
import socket
import struct
import subprocess
import sys
import threading
import time

from gi.repository import Gio, GLib

sys.dont_write_bytecode = True


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
two = load("ims", os.path.join(HERE, "../bearers/ims.py"))
run, calls, Failed, pause, MM = two.run, two.calls, two.Failed, two.pause, two.MM
bench = None    # bench.py of imsd
IMSD = None
IFACE = "io.github.masterxq.ModemManager1.Modem.Ims"
UID = 2900
RAND, AUTN = bytes(range(64, 80)).hex(), bytes(range(80, 96)).hex()
RES, CK, IK = bytes(range(1, 9)).hex(), bytes(range(16, 32)).hex(), bytes(range(32, 48)).hex()
AUTS = bytes(range(100, 114)).hex()
PCSCF = ["fd00:1::2", "fd00:1::3", "fd00:1::4"]
PCSCF4 = "10.9.0.2"
IMEI = "001100110011002"
KEEP = ("disable_ipv6", "addr_gen_mode", "accept_ra", "accept_ra_defrtr", "accept_ra_pinfo", "autoconf", "use_tempaddr")


def imsi(slot):
    return "00101000000000%d" % slot


def later(seconds=600):
    """The time a registration expires, as the service tells it: a fixed one is over on a computer that has been on for long."""
    return int((time.clock_gettime(time.CLOCK_BOOTTIME) + seconds) * 1000)


def sh(*args):
    p = subprocess.run(args, capture_output=True, text=True)
    if p.returncode:
        raise Failed("%s: %s" % (" ".join(args), p.stderr.strip()))
    return p.stdout


def dotted(address):
    return ".".join(str(x) for x in socket.inet_pton(socket.AF_INET6, address))


# ---- net devices ----------------------------------------------------------------

def tun(name, raw):
    fd = os.open("/dev/net/tun", os.O_RDWR | os.O_NONBLOCK)
    fcntl.ioctl(fd, 0x400454CA, struct.pack("16sH22x", name.encode(), 0x1001))     # TUNSETIFF: IFF_TUN | IFF_NO_PI
    if raw:
        fcntl.ioctl(fd, 0x400454CD, 519)                                           # TUNSETLINK: ARPHRD_RAWIP
    return fd


def checksum(src, dst, body):
    data = src + dst + struct.pack("!II", len(body), 58) + body + b"\0" * (len(body) % 2)
    s = sum(struct.unpack("!%dH" % (len(data) // 2), data))
    while s >> 16:
        s = (s & 0xffff) + (s >> 16)
    return ~s & 0xffff


class Wires:
    """What is behind the net devices: the router of each PDN and the way to the P-CSCFs."""

    def __init__(self, log):
        self.log = log
        self.fds = {n: tun("ccmni%d" % n, True) for n in range(8)}
        self.advertise = True
        self.lock = threading.RLock()
        self.prefixes = {}          # ccmni -> prefix
        self.solicited = []         # (ccmni, source address)
        self.sent = {n: [] for n in range(8)}   # packets of the phone without IPv6 management
        with open("/run/netns/net") as f, open("/proc/thread-self/ns/net") as back:
            os.setns(f.fileno(), os.CLONE_NEWNET)
            self.net = tun("net0", True)
            os.setns(back.fileno(), os.CLONE_NEWNET)
        for a in PCSCF:
            sh("ip", "-n", "net", "addr", "add", a + "/128", "dev", "net0", "nodad")
        sh("ip", "-n", "net", "addr", "add", PCSCF4 + "/32", "dev", "net0")
        sh("ip", "-n", "net", "link", "set", "net0", "up")
        sh("ip", "-n", "net", "link", "set", "lo", "up")
        for r in ("2001:db8::/32", "192.0.2.0/24"):
            sh("ip", "-n", "net", "route", "add", r, "dev", "net0")
        threading.Thread(target=self.run, daemon=True).start()

    def run(self):
        while True:
            for fd in select.select([self.net, *self.fds.values()], [], [])[0]:
                try:
                    p = os.read(fd, 65535)
                except OSError:
                    continue
                if fd == self.net:
                    dst = p[24:40] if p[0] >> 4 == 6 else p[16:20]
                    for n, prefix in list(self.prefixes.items()):
                        if dst.startswith(prefix):
                            self.write(self.fds[n], p)
                    continue
                n = next(n for n, f in self.fds.items() if f == fd)
                if p[0] >> 4 == 6 and p[6] == 58:
                    if p[40] == 133:
                        self.solicited.append((n, socket.inet_ntop(socket.AF_INET6, p[8:24])))
                        with self.lock:
                            if self.advertise and n in self.prefixes:
                                self.router(n)
                    continue
                if p[0] >> 4 == 6 and p[6] == 0:    # MLD
                    continue
                self.sent[n].append(p)
                self.write(self.net, p)

    @staticmethod
    def write(fd, p):
        try:
            os.write(fd, p)
        except OSError:
            pass

    def router(self, n, prefix=None, lifetime=600):
        """A router advertisement with everything that must not be taken: default route, another route, a DNS server."""
        prefix = prefix or self.prefixes[n]
        body = struct.pack("!BBHBBHII", 134, 0, 0, 64, 0, 1800, 0, 0)
        body += struct.pack("!BBBBIII", 3, 4, 64, 0x40, lifetime, lifetime, 0) + prefix + bytes(8)
        body += struct.pack("!BBBBI", 24, 2, 32, 0, 1800) + socket.inet_pton(socket.AF_INET6, "fd00:77::")[:8]
        body += struct.pack("!BBHI", 25, 3, 0, 1800) + socket.inet_pton(socket.AF_INET6, "fd00:53::1")
        src, dst = (socket.inet_pton(socket.AF_INET6, a) for a in ("fe80::ffff", "ff02::1"))
        body = body[:2] + struct.pack("!H", checksum(src, dst, body)) + body[4:]
        self.write(self.fds[n], struct.pack("!IHBB", 6 << 28, len(body), 58, 255) + src + dst + body)


def device(name):
    """State of a net device: up, MTU, addresses, routes, settings."""
    up = bool(int(open("/sys/class/net/%s/flags" % name).read(), 16) & 1)
    lines = sh("ip", "-o", "addr", "show", "dev", name).splitlines()
    routes = sh("ip", "-6", "route", "show", "dev", name) + sh("ip", "-4", "route", "show", "dev", name)
    return {"up": up, "mtu": int(open("/sys/class/net/%s/mtu" % name).read()),
            "addresses": [re.search(r"inet6? ([^ /]+)", l).group(1) for l in lines],
            "routes": [r.strip() for r in routes.splitlines()],
            "settings": [open("/proc/sys/net/ipv6/conf/%s/%s" % (name, k)).read().strip() for k in KEEP]}


# ---- the modem --------------------------------------------------------------------

class Card:
    """The AT channel of a SIM card. A command without an answer blocks it for good, as in the modem."""

    def __init__(self, tag, slot, log):
        self.slot, self.log = slot, lambda text: log("card%d %s" % (slot, text))
        self.commands, self.conn, self.blocked = [], None, False
        self.channel = 0            # logical channel of the USIM
        self.answers = []           # one for each AUTHENTICATE; None: never one, (seconds, text): late
        self.usual = "DB08%s10%s10%s9000" % (RES, CK, IK)
        self.error = None           # instead of the reply to AT+ESIMAPP
        self.asked = []             # (channel, command) of each AUTHENTICATE
        name = "abstract:mm-calls-%s-c%d-card" % (tag, slot)
        self.names = [name]
        self.service = Gio.SocketService()
        self.service.add_address(Gio.UnixSocketAddress.new_with_type(list(name.encode()), Gio.UnixSocketAddressType.ABSTRACT),
                                 Gio.SocketType.STREAM, Gio.SocketProtocol.DEFAULT, None)
        self.service.connect("incoming", self.incoming)
        self.service.start()

    def incoming(self, _service, conn, _source):
        self.conn = conn
        calls.Modem.read(self, conn, "", b"")
        return False

    read = calls.Modem.read

    def send(self, text):
        self.log("<- " + text)
        try:
            self.conn.get_output_stream().write_all(("\r\n%s\r\n" % text).encode(), None)
        except GLib.Error:
            pass

    def reply(self, text):
        self.send(text if re.match(r"ERROR|\+CME", text) else text + "\r\n\r\nOK")

    def apdu(self, text):
        self.reply('+CGLA: %d,"%s"' % (len(text), text))

    def command(self, _ch, line):
        self.log("-> " + line)
        self.commands.append(line)
        if self.blocked:
            self.send("ERROR")
            return
        if line == "AT+ESIMAPP=1,0":
            self.reply(self.error or '+ESIMAPP: 1,%d,"A000","USIM",0,1,3,3,10,10' % self.channel)
            return
        m = re.fullmatch(r'AT\+CGLA=(\d+),(\d+),"([0-9A-Fa-f]*)"', line)
        if not m or int(m.group(2)) != len(m.group(3)):
            self.send("ERROR")
            return
        self.asked.append((int(m.group(1)), m.group(3)))
        if m.group(3)[2:4] == "C0":
            self.apdu(self.rest)
            return
        a = self.answers.pop(0) if self.answers else self.usual
        if a is None:
            self.blocked = True
        elif isinstance(a, tuple):
            self.blocked = True

            def late():
                self.blocked = False
                self.apdu(a[1])
            GLib.timeout_add(int(a[0] * 1000), late)
        elif a[:1] == "+" or a == "ERROR":
            self.reply(a)
        else:
            self.apdu(a)


class Network(two.Network):
    """Notes the state of a net device when the modem may give it to another PDN."""

    def run(self, cmd):
        m = re.match(r'\+EIF=(\d+),"ifst","(up|down)"', cmd)
        if m:
            self.confirmed.append((m.group(2), int(m.group(1)) % 100, device("ccmni%d" % (int(m.group(1)) % 100))))
        return super().run(cmd)


class Slot(two.Slot):
    technology, registration = 7, 1
    family = 6
    rsrp = -90

    def __init__(self, tag, number, network, log):
        super().__init__(tag, number, network, log)
        self.releases = []          # state of the net device when its PDN was released
        self.legs = set()           # ids of calls over IMS that the modem has a part in
        self.change = self.shape
        self.wlan = {}              # Wi-Fi calling as the modem was told
        self.operator_format = 0    # of AT+COPS?

    def command(self, ch, line):
        if line == "AT+CLCC" and any(c.idx in self.legs for c in self.calls):   # as on the device
            self.log("%s -> %s" % (ch, line))
            self.commands.append(line)
            self.send(ch, "\r\nERROR\r\n")
            return
        super().command(ch, line)

    def run(self, cmd):
        if cmd in ("+CREG?", "+CGREG?", "+CEREG?"):
            return '%s: 2,%d,"0001","0000ABCD",%d' % (cmd[:-1], self.registration, self.technology)
        m = re.match(r'\+EIMSCFG=1,0,([01]),0,0,1$|\+EWFCP=(\d)$|\+EWIFI(EN|ASC|ADDR|SIGLVL)="wlan0",(-?\d+)?', cmd)
        if m:
            key = next(k for k in ("EIMSCFG", "EWFCP", "EN", "ASC", "ADDR", "SIGLVL") if k in cmd)
            self.wlan[key] = int(m.group(1) or m.group(2) or m.group(4) or 0)
        if cmd.startswith("+COPS=3,"):
            self.operator_format = int(cmd[8:])
            return ""
        if cmd == "+COPS?":
            return '+COPS: 0,%d,"%s",7' % (self.operator_format, "00101" if self.operator_format == 2 else "Test")
        if cmd == "+CESQ":
            return "+CESQ: 99,99,255,255,20,%d" % (self.rsrp + 141)
        if cmd == "+CIMI":
            return self.bench.operator + imsi(self.number)[5:]
        if cmd == "+CRSM=176,28589,0,0,4":
            return '+CRSM: 144,0,"00000002"'
        if cmd.startswith("+CRSM=176,28599"):
            return '+CRSM: 144,0,"%s"' % self.bench.emergency.ljust(30, "F")
        m = re.match(r"\+EAPNACT=0,(\d+),1", cmd)
        if m and int(m.group(1)) in self.pdns and self.pdns[int(m.group(1))].kind == "ims":     # and not refused
            self.releases.append(device("ccmni%d" % (self.pdns[int(m.group(1))].id % 100)))
            return self.ends(self.pdns[int(m.group(1))], super().run, cmd)
        return super().run(cmd)

    def in_front(self):
        w = self.wlan
        return w.get("EIMSCFG") == 1 and w.get("EWFCP") == 1 and w.get("EN") == 1 and w.get("ASC") == 1 and w.get("SIGLVL", -99) > -80

    def ends(self, p, f, *a, **kw):
        """No packet for the PDN from here on, also none another thread is about to send."""
        with self.bench.wires.lock:
            self.bench.wires.prefixes.pop(p.id % 100, None)
            return f(*a, **kw)

    def gone(self, apn, **kw):
        return self.ends(self.pdn(apn), super().gone, apn, **kw)

    def shape(self, p):
        if p.kind != "ims":
            return
        n = p.id % 100
        if self.family == 6:
            p.pcscf = [dotted(a) for a in PCSCF]
            self.bench.wires.prefixes[n] = socket.inet_pton(socket.AF_INET6, "2001:db8:%x::" % (0x1000 + p.id))[:8]
        else:
            p.v4, p.v6, p.pcscf = "192.0.2.%d" % (100 + p.host), "", [PCSCF4]
            self.bench.wires.prefixes[n] = socket.inet_aton(p.v4)
        self.bench.change(p)

    def register(self, stat, technology=7):
        self.registration, self.technology = stat, technology
        for r in "+CREG", "+CGREG", "+CEREG":
            self.urc('%s: %d,"0001","0000ABCD",%d' % (r, stat, technology))


# ---- the service --------------------------------------------------------------------

class Service:
    """Speaks the channel as imsd does, or wrongly."""

    magic, name = "imsd-modem", "sim"

    def __init__(self, b, slot=1, hello=True, version=1, uid=UID):
        self.b, self.slot, self.version, self.got = b, slot, version, []
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        os.setegid(uid)
        os.seteuid(uid)
        try:
            self.sock.connect("%s/%s%d" % (b.channel, self.name, slot))
        except OSError as e:
            self.sock.close()
            raise Failed("connect: %s" % e) from None
        finally:
            os.seteuid(0)
            os.setegid(0)
        self.sock.setblocking(False)
        self.open = True
        self.watch = GLib.io_add_watch(self.sock.fileno(), GLib.IO_IN | GLib.IO_HUP, self.readable)
        self.on = lambda m: None
        if hello:
            self.send("hello", 0)

    def readable(self, _fd, _condition):
        try:
            data = self.sock.recv(8192).decode()
        except (BlockingIOError, ConnectionResetError):     # reset: the peer closed without reading; what it wrote comes after the error
            return True
        except OSError:
            data = ""
        if not data:
            self.open = False
            return False
        head, *lines = data.rstrip("\n").split("\n")
        magic, version, kind, slot, generation = head.split(" ")
        if (magic, version, slot) != (self.magic, "1", str(self.slot)):
            raise Failed("header: " + head)
        m = {"type": kind, "generation": int(generation), **dict(l.split("=", 1) for l in lines)}
        self.b.log("%s%d <- %s %s" % (self.name, self.slot, head, lines))
        self.got.append(m)
        self.on(m)
        return True

    def send(self, kind, generation, **fields):
        self.raw(self.magic + " %d %s %d %d\n" % (self.version, kind, self.slot, generation) +
                 "".join("%s=%s\n" % x for x in fields.items()))

    def raw(self, text):
        self.b.log("%s%d -> %s" % (self.name, self.slot, text.strip().replace("\n", " | ")))
        try:
            self.sock.send(text.encode())
        except OSError:
            pass

    def all(self, kind):
        return [m for m in self.got if m["type"] == kind]

    def session(self, seconds=15, count=1):
        self.b.wait(lambda: len(self.all("session")) >= count, "session %d" % count, seconds)
        self.now = self.all("session")[-1]
        return self.now

    def status(self, registration, voice="no", reason="none", until=0):
        self.send("status", self.now["generation"], registration=registration, voice=voice, reason=reason, until=until)

    def ask(self, ident, rand=RAND, autn=AUTN, app="usim", generation=None):
        self.send("aka", generation or self.now["generation"], id=ident, app=app, rand=rand, autn=autn)

    def answer(self, ident, seconds=5):
        self.b.wait(lambda: [m for m in self.all("aka-result") if m["id"] == str(ident)], "answer %d" % ident, seconds)
        return [m for m in self.all("aka-result") if m["id"] == str(ident)][-1]

    def close(self):
        if self.open:
            GLib.source_remove(self.watch)
        self.open = False
        self.sock.close()


class Bench(two.Bench):
    model, service_installed, card_channels, wish = True, True, (1, 2), (1,)
    emergency = "11F5FF21F3FF"      # EF_ECC: 115, 123
    operator, tunnel_installed = "00101", False

    def __init__(self, build, name, verbose, keep):
        super().__init__(build, name, verbose, keep)
        tag = "%d-%s" % (os.getpid(), name)
        for s in self.slots.values():
            s.service.stop()
            s.service.close()
        self.network.service.stop()
        self.network.service.close()
        self.network = Network(tag + "-net", self.log)
        self.network.confirmed = []
        self.slots = {n: Slot(tag + "-n", n, self.network, self.log) for n in (1, 2)}
        for s in self.slots.values():
            s.bench = self
        self.use(1)
        self.cards = {n: Card(tag, n, self.log) for n in self.card_channels}
        self.wires = Wires(self.log)
        self.change, self.trouble = lambda p: None, []
        self.root = os.path.join(self.dir, "root")
        self.channel = self.root + "/run/imsd-modem"
        self.options = ["--test-ims-root=" + self.root]
        os.chmod(self.dir, 0o755)
        os.makedirs(self.root + "/run")
        self.daemons, self.services, self.secrets = {}, [], [RAND, AUTN, RES, CK, IK, AUTS]

    def begin(self):
        if self.model:
            os.makedirs(self.root + "/usr/share/tuxling/default")
            with open(self.root + "/usr/share/tuxling/default/tuxling-ims", "w") as f:
                f.write("IMS_VOLTE=yes\n" + "IMS_VOWIFI=yes\n" * self.tunnel_installed)
        if self.tunnel_installed:
            os.mkdir(self.root + "/run/imsd-tunnel")
        if self.service_installed:
            os.mkdir(self.channel)
            os.chown(self.channel, UID, UID)
            os.chmod(self.channel, 0o2750)
        # the card channel is one of the ports of the SIM
        for n, c in self.cards.items():
            self.slots[n].names = self.slots[n].names + c.names
        self.routes = open(self.dir + "/routes", "w")
        self.monitor = subprocess.Popen(["ip", "monitor", "route"], stdout=self.routes)
        super().begin()
        self.before = {n: device("ccmni%d" % n) for n in range(8)}

    def desire(self, on, slot=1, wait=True):
        r = self.request(self.modems[slot], IFACE, "SetVolteDesired", GLib.Variant("(b)", (on,)))
        if wait:
            self.done(r)
        return r

    def ims(self, slot=1):
        return self.dbus(self.modems[slot], "org.freedesktop.DBus.Properties", "GetAll", GLib.Variant("(s)", (IFACE,)))[0]

    def shows(self, registration, reason, slot=1, seconds=5, voice="no", supported=None, pending=None):
        def good():
            p = self.ims(slot)
            return (p["VolteRegistration"], p["VolteReason"], p["VolteVoice"]) == (registration, reason, voice) and \
                supported in (None, p["VolteSupported"]) and pending in (None, p["ChangePending"])
        try:
            self.wait(good, "", seconds)
        except Failed as e:
            if "ended" in str(e):
                raise
            raise Failed("SIM %d: expected %s/%s/%s, got %s" % (slot, registration, reason, voice, self.ims(slot))) from None

    def serve(self, slot=1, **kw):
        self.wait(lambda: os.path.exists("%s/sim%d" % (self.channel, slot)), "socket of SIM %d" % slot)
        s = Service(self, slot, **kw)
        self.services.append(s)
        return s

    def running(self, slot=1):
        """The usual way to a session."""
        self.desire(True, slot)
        s = self.serve(slot)
        m = s.session()
        return s, m

    def wait_end(self, s):
        manager = self.procs.pop(1)
        for _ in range(500):
            pause(0.02)
            for m in s.all("stop"):
                s.send("stopped", m["generation"])
            if manager.poll() is not None:
                break
        self.is_true(manager.poll() == 0, "ModemManager: %s" % manager.poll())
        self.is_true(not s.open, "channel still open")
        self.end = lambda: None

    def ims_pdn(self, slot=1):
        return self.slots[slot].pdn("ims")

    def gone(self, slot=1, seconds=5, released=True):
        """The PDN and everything about its net device is gone, and in that order."""
        self.wait(lambda: not self.ims_pdn(slot), "end of the PDN of SIM %d" % slot, seconds)
        pause(0.3)
        if released:
            r = self.slots[slot].releases[-1]
            if r["up"] or r["addresses"]:
                raise Failed("net device still in use when the PDN was released: %s" % r)
        self.clean()

    def clean(self):
        for n, before in self.before.items():
            now = device("ccmni%d" % n)
            if now != before:
                raise Failed("ccmni%d was %s, is %s" % (n, before, now))

    def activations(self, slot=1):
        return len([c for c in self.sent(slot, r'AT\+EAPNACT=1,"ims"')])

    def is_true(self, good, what):
        if not good:
            raise Failed(what)

    def main_channel(self, slot=1):
        """The channels ModemManager works with still answer."""
        self.use(slot)
        r = self.request(self.modems[slot], MM + ".Modem", "Command", GLib.Variant("(su)", ("+CSQ", 3)))
        self.done(r)

    # the real imsd
    def daemon(self, slot=1, **env):
        state = "%s/state%d" % (self.dir, slot)
        if not os.path.exists(state):
            os.mkdir(state)
            os.chown(state, UID, UID)
        caps = "+net_admin,+wake_alarm"
        self.daemons[slot] = subprocess.Popen(
            ["/usr/bin/setpriv", "--reuid=%d" % UID, "--regid=%d" % UID, "--clear-groups", "--no-new-privs", "--inh-caps=-all," + caps,
             "--ambient-caps=-all," + caps, "--bounding-set=-all," + caps, IMSD, "--slot", str(slot)],
            env={"PATH": "/nonexistent", "HOME": "/nonexistent", "IMSD_CHANNEL_DIR": self.channel, "RUNTIME_DIRECTORY": state, **env},
            stdout=open("%s/imsd%d.log" % (self.dir, slot), "a"), stderr=subprocess.STDOUT)
        return self.daemons[slot]

    def thread(self, f, *args, seconds=20):
        """The network of bench.py blocks, the modem lives in the main loop."""
        out = []

        def work():
            try:
                out.append(f(*args))
            except Exception as e:      # shown below
                out.append(e)
        threading.Thread(target=work, daemon=True).start()
        self.wait(lambda: out, "%s of the network" % getattr(f, "__name__", "step"), seconds)
        if isinstance(out[0], Exception):
            raise Failed("network: %r" % out[0])
        return out[0]

    def registered(self, slot=1, **kw):
        """A registration at the network, up to the state on D-Bus."""
        out = self.thread(self.peer.register, kw.get("expires", 600), 15)
        self.is_true(out[1], "no protected REGISTER")
        self.shows("yes", "none", slot, supported="yes", voice=kw.get("voice", "no"))
        return out

    def provider(self):
        """The network answers for the address the phone will have; it is known when the first REGISTER comes."""
        self.peer = bench.Network()
        challenge = self.peer.challenge

        def with_address(reg, at, peer, *a):
            self.peer.ue = peer[0]
            return challenge(reg, at, peer, *a)
        self.peer.challenge = with_address
        return self.peer

    def default_routes(self):
        """Every default route over a net device of the modem so far, however short. No other bearer sets one up here."""
        with open(self.routes.name) as f:
            return [l.strip() for l in f if re.match(r"(default|::/0|0\.0\.0\.0/0|fd00:77).*ccmni", l)]

    def close(self):
        self.monitor.kill()
        self.monitor.wait()
        for d in self.daemons.values():
            if d.poll() is None:
                d.kill()
                d.wait()
        for n in self.daemons:
            with open("%s/imsd%d.log" % (self.dir, n)) as f:
                self.lines += ["imsd%d: %s" % (n, l.rstrip()) for l in f]
        for s in self.services:
            s.close()
        for c in self.cards.values():
            c.service.stop()
            c.service.close()
        super().close()

    def journal(self):
        self.mmlog.flush()
        with open(self.mmlog.name) as f:
            return f.read()

    def end(self):
        super().end()
        self.is_true(not self.default_routes(), "there was a route: %s" % self.default_routes()[:3])
        text = self.journal().lower()
        found = [s for s in self.secrets if s.lower() in text]
        self.is_true(not found, "in the log of ModemManager: %s" % found)
        self.is_true(not self.trouble, "%s" % self.trouble)
        self.is_true("critical" not in text, "critical: %s" % [l for l in text.splitlines() if "critical" in l][:3])
        for s in self.slots.values():
            bad = [c for c in s.commands + self.network.commands if re.search("ESIMAPP|CGLA|EAUTH|ESIMAUTH|CCHO|CCHC", c)]
            self.is_true(not bad, "command for the card on a channel of ModemManager: %s" % bad)
        for c in self.cards.values():
            bad = [x for x in c.commands if not re.match(r'AT\+(ESIMAPP=1,0$|CGLA=)', x)]
            self.is_true(not bad, "on the channel of the card: %s" % bad)


# ==== with a stand-in for the service ==================================================

def session_values(b):
    """The session: identity from the card, the address of the net device, and what else is on the device."""
    b.internet()
    s, m = b.running()
    p = b.ims_pdn()
    dev = "ccmni%d" % (p.id % 100)
    d = device(dev)
    prefix = "2001:db8:%x:" % (0x1000 + p.id)
    want = {"imsi": imsi(1), "mcc": "001", "mnc": "01", "imei": IMEI, "app": "usim", "dev": dev, "pcscf": ",".join(PCSCF),
            "service": "yes", "emergency": "115,123", "address": m["address"], "ebi": "5",
            "access": "lte-fdd", "plmn": "00101", "tac": "0001", "cell": "000abcd"}
    b.is_true({k: v for k, v in m.items() if k not in ("type", "generation")} == want, "session: %s" % m)
    b.is_true(m["address"].startswith(prefix) and m["address"] in d["addresses"], "address %s, on the device %s" % (m["address"], d))
    b.is_true(m["generation"] > 0 and m["generation"] <= time.clock_gettime(time.CLOCK_BOOTTIME) * 1000, "generation")
    ll = "fe80::%x" % p.host
    b.is_true(sorted(d["addresses"]) == sorted([ll, m["address"]]), "addresses: %s" % d)
    b.is_true(all(src == ll for n, src in b.wires.solicited), "router solicited from %s" % b.wires.solicited)
    b.is_true(d["mtu"] == 1400, "MTU %d" % d["mtu"])
    # nothing by which anything else would leave there
    b.is_true(all(re.match(r"(fe80::/64|2001:db8:[0-9a-f]+::/64) ", r) for r in d["routes"]) and "default" not in sh("ip", "-6", "route"),
              "routes: %s" % d["routes"])
    b.is_true("fd00:53" not in open("/etc/resolv.conf").read() if os.path.exists("/etc/resolv.conf") else True, "DNS server")
    b.shows("pending", "none", supported="unknown")
    st = os.stat(b.channel + "/sim1")
    b.is_true((st.st_mode & 0o777, st.st_uid, st.st_gid) == (0o660, 0, UID), "socket: %s" % (st,))
    b.is_true(sorted(os.listdir(b.channel)) == ["sim1"], "channel: %s" % os.listdir(b.channel))
    b.is_true(len(s.all("hello")) == 1, "hello")


def session_other_sim(b):
    """On the SIM without the data role, whose modem object has no net ports."""
    b.internet()
    s, m = b.running(2)
    b.is_true(m["imsi"] == imsi(2), "identity: %s" % m)
    b.is_true(not b.activations(1), "sent on SIM 1")
    b.desire(False, 2, wait=False)
    b.wait(lambda: s.all("stop"), "stop")
    s.send("stopped", m["generation"])
    b.gone(2)


def both_sims(b):
    b.internet()
    s1, m1 = b.running(1)
    s2, m2 = b.running(2)
    b.is_true(m1["dev"] != m2["dev"] and m1["generation"] != m2["generation"], "the same: %s %s" % (m1, m2))
    s1.ask(1)
    s2.ask(1)
    b.is_true(s1.answer(1)["result"] == s2.answer(1)["result"] == "ok", "cards")
    b.desire(False, 1, wait=False)
    b.wait(lambda: s1.all("stop"), "stop")
    s1.send("stopped", m1["generation"])
    b.wait(lambda: not b.ims_pdn(1), "end of the PDN of SIM 1")
    pause(0.3)
    b.is_true(b.ims_pdn(2) and s2.open and not s2.all("stop") and device(m2["dev"])["up"], "SIM 2 has lost it as well")


def switch_off(b):
    """stop, stopped, net device, bearer; the client's call ends when that is done."""
    b.internet()
    s, m = b.running()
    s.status("yes", "yes", until=later())
    b.shows("yes", "none", supported="yes")     # voice stays "no"
    order = []
    s.on = lambda x: order.append((x["type"], bool(b.ims_pdn()), device(m["dev"])["up"]))
    r = b.desire(False, wait=False)
    b.wait(lambda: s.all("stop"), "stop")
    stop = s.all("stop")[0]
    b.is_true((stop["reason"], stop["network"], stop["limit"], stop["generation"]) == ("disabled", "yes", "3000", m["generation"]), "stop: %s" % stop)
    b.is_true(order == [("stop", True, True)], "bearer and device at the stop: %s" % order)
    pause(1)
    b.is_true(b.ims_pdn(), "not waited for the service")
    s.send("stopped", m["generation"])
    b.gone()
    b.done(r)
    b.shows("no", "none", supported="yes")
    b.wait(lambda: not s.open and not os.listdir(b.channel), "end of the channel")
    b.is_true(len(b.prop(b.modems[1], MM + ".Modem", "Bearers")) == 1, "bearer object left")
    # and again
    s, m2 = b.running()
    b.is_true(m2["generation"] > m["generation"], "generation: %s" % m2)


def stop_limit(b):
    """A service that does not say "stopped"."""
    b.internet()
    s, m = b.running()
    start = time.monotonic()
    b.desire(False, wait=False)
    b.gone()
    took = time.monotonic() - start
    b.is_true(2.9 < took < 4.5, "took %.1f s" % took)


def flight_mode(b):
    """The registration ends before ModemManager disconnects the bearers; afterwards everything comes back."""
    s, m = b.running()
    b.use(1)
    r = b.request(b.path, MM + ".Modem", "Enable", GLib.Variant("(b)", (False,)))
    b.wait(lambda: s.all("stop"), "stop")
    stop = s.all("stop")[0]
    b.is_true((stop["reason"], stop["network"]) == ("flight-mode", "yes") and b.ims_pdn(), "stop: %s" % stop)
    pause(0.5)
    b.is_true(b.ims_pdn() and not b.sent(1, r"AT\+CFUN"), "not waited: %s" % b.sent(1, r"AT\+CFUN"))
    s.send("stopped", m["generation"])
    b.wait(lambda: r, "Enable", 20)
    b.is_true(r[0] == "ok", "Enable: %s" % r)
    b.gone()
    b.is_true(not os.listdir(b.channel), "channel still there")
    b.done(b.request(b.path, MM + ".Modem", "Enable", GLib.Variant("(b)", (True,))))
    s = b.serve()
    b.is_true(s.session(20)["generation"] > m["generation"], "generation")


def sim_change(b):
    """The card is pulled out: nobody waits, and there is a new modem object."""
    s, m = b.running()
    b.slots[1].urc("+ESIMS: 0,11")
    b.wait(lambda: s.all("stop"), "stop")
    stop = s.all("stop")[0]
    b.is_true((stop["reason"], stop["network"], stop["limit"]) == ("sim-change", "no", "0"), "stop: %s" % stop)
    b.wait(lambda: not device(m["dev"])["up"], "net device down", 2)
    pause(3)
    b.clean()


def modem_reset(b):
    """The modem is given up, here because it answers nothing any more."""
    s, m = b.running()
    b.slots[1].hold = {"+CSQ"}
    for i in range(10):
        b.request(b.modems[1], MM + ".Modem", "Command", GLib.Variant("(su)", ("+CSQ", 1)))
    b.wait(lambda: not s.open, "end of the channel", 15)
    b.is_true([x["reason"] for x in s.all("stop")] == ["modem-reset"], "stop: %s" % s.all("stop"))
    pause(0.5)
    b.clean()


def manager_stopped(b):
    """ModemManager ends in good order."""
    s, m = b.running()
    b.procs[1].terminate()
    b.wait_end(s)
    b.is_true([(x["reason"], x["network"]) for x in s.all("stop")] in ([("modem-reset", "no")], [("flight-mode", "yes")]), "stop: %s" % s.all("stop"))
    b.clean()


def bearer_lost(b):
    """The network takes the PDN away: another one, with another generation."""
    s, m = b.running()
    b.slots[1].gone("ims")
    b.wait(lambda: s.all("stop"), "stop")
    stop = s.all("stop")[0]
    b.is_true((stop["reason"], stop["network"]) == ("bearer-lost", "no"), "stop: %s" % stop)
    b.shows("no", "no-network")
    b.gone(released=False)
    b.is_true(s.session(32, 2)["generation"] > m["generation"], "generation")


def refused(b):
    """The network has no such PDN: not again and again, soon after the network was away, and the internet stays."""
    b.internet()
    b.slots[1].reject = {"ims": 4148}
    b.desire(True)
    b.serve()
    b.shows("no", "data-rejected", seconds=20)
    n = b.activations()
    pause(10)
    b.is_true(b.activations() == n, "%d attempts, then %d" % (n, b.activations()))
    b.clean()
    b.slots[1].reject = {}
    b.slots[1].register(2, 0)
    b.shows("no", "no-network")
    b.slots[1].register(1)
    b.services[0].session(12)


def no_pcscf(b):
    b.change = lambda p: p.pcscf.clear()
    b.desire(True)
    s = b.serve()
    b.shows("no", "data-rejected", seconds=20)
    b.wait(lambda: not b.ims_pdn(), "end of the PDN")
    b.is_true(not s.all("session"), "session without a P-CSCF")
    b.clean()


def no_advertisement(b):
    """No address: nothing for the service, and the PDN is given back."""
    b.wires.advertise = False
    b.desire(True)
    s = b.serve()
    b.wait(lambda: b.wires.solicited, "router solicitation", 15)
    b.shows("no", "timeout", seconds=35)
    b.gone()
    b.is_true(not s.got[1:], "messages: %s" % s.got)


def address_change(b):
    """Another prefix on the same bearer: another generation. No address any more: stop, and one again when there is one."""
    s, m = b.running()
    n = int(m["dev"][5:])
    new = socket.inet_pton(socket.AF_INET6, "2001:db8:aaaa::")[:8]
    b.wires.router(n, new)
    pause(1)
    b.is_true(len(s.all("session")) == 1, "session although the address is still there")
    b.wires.router(n, lifetime=0)       # the kernel keeps it for 2 hours: take it away
    sh("ip", "addr", "del", m["address"] + "/64", "dev", m["dev"])
    m2 = s.session(5, 2)
    b.is_true(m2["address"].startswith("2001:db8:aaaa:") and m2["generation"] > m["generation"] and not s.all("stop"), "session: %s" % m2)
    sh("ip", "addr", "del", m2["address"] + "/64", "dev", m["dev"])
    b.wait(lambda: s.all("stop"), "stop")
    b.is_true(s.all("stop")[0]["generation"] == m2["generation"] and s.all("stop")[0]["network"] == "no", "stop: %s" % s.all("stop"))
    b.shows("pending", "none")
    b.wires.router(n, new)
    b.is_true(s.session(5, 3)["generation"] > m2["generation"], "generation")
    b.is_true(b.activations() == 1, "bearer connected again")


class Flood:
    """The unknown program that switches every net device on, and a network that never stops with its advertisements."""

    def __init__(self, b, raise_all=True):
        self.b, self.raise_all, self.on = b, raise_all, True
        self.t = threading.Thread(target=self.run, daemon=True)
        self.t.start()

    def run(self):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        while self.on:
            for n in range(8):
                if self.raise_all:
                    with contextlib.suppress(PermissionError):      # Service changes the user for a moment, for all threads
                        fcntl.ioctl(s, 0x8914, struct.pack("16sH14x", b"ccmni%d" % n, 0x1091))     # SIOCSIFFLAGS: IFF_UP
            with self.b.wires.lock:
                for n in self.b.wires.prefixes:
                    self.b.wires.router(n)
            time.sleep(0.002)

    def stop(self):
        self.on = False
        self.t.join()


def never_a_default_route(b):
    """Whatever anybody does with the devices, for a bearer of the plugin itself and for one a client asked for."""
    for n in range(8):
        sh("ip", "link", "set", "ccmni%d" % n, "up")
    f = Flood(b)
    b.internet()
    for i in range(3):
        s, m = b.running()
        b.is_true(m["address"] in device(m["dev"])["addresses"], "no address: %s" % device(m["dev"]))
        b.desire(False, wait=False)
        b.wait(lambda: s.all("stop"), "stop")
        s.send("stopped", m["generation"])
        b.wait(lambda: not b.ims_pdn(), "end of the PDN")
        b.wait(lambda: not os.listdir(b.channel), "end")
    ims = b.bearer(2)
    for i in range(3):
        b.done(b.bring_up(ims))
        pause(0.3)
        b.done(b.take_down(ims))
    b.done(b.bring_up(ims))
    b.slots[2].gone("ims")
    b.wait(lambda: not b.on(ims), "end of the bearer")
    pause(0.3)
    f.stop()
    # and the test sees one when there is one
    b.is_true(not b.default_routes(), "routes: %s" % b.default_routes()[:3])
    sh("ip", "link", "set", "ccmni3", "up")
    b.wires.router(3, bytes(8))
    b.wait(b.default_routes, "the default route with the settings of the kernel")
    open(b.routes.name, "w").close()


def attempt_fails(b):
    """The PDN is there, but the bearer is not: the device is left as it was all the same."""
    f = Flood(b)
    b.internet()
    ims = b.bearer(1)
    slot, activate = b.slots[1], b.slots[1].run

    def no_address(cmd):
        return None if cmd.startswith(("+CGPADDR", "+EPDN")) else activate(cmd)
    slot.run = no_address
    slot.details = lambda p: '+CGCONTRDP: %d,5,"%s"' % (p.cid, p.reported)
    b.done(b.bring_up(ims), 20, error=".")
    b.wait(lambda: not b.ims_pdn(), "end of the PDN")
    f.stop()
    pause(0.3)
    for n in range(8):
        sh("ip", "link", "set", "ccmni%d" % n, "down")
    b.clean()


def release_refused(b):
    """The modem does not let go of the PDN: its device stays safe, and the next attempt releases it."""
    f = Flood(b)
    ims = b.bearer(1)
    b.done(b.bring_up(ims))
    b.slots[1].release_error = 53759
    b.done(b.take_down(ims))
    b.is_true(b.ims_pdn(), "the test wants a PDN that is still there")
    pause(0.5)
    b.is_true(not b.default_routes(), "routes: %s" % b.default_routes()[:3])
    b.slots[1].release_error = None
    b.done(b.bring_up(ims), 20)
    b.done(b.take_down(ims))
    b.wait(lambda: not b.ims_pdn(), "end of the PDN")
    f.stop()


def internet_at_the_same_time(b):
    """The internet connects while a bearer for IMS of the other SIM is being set up, on a device that was kept for that."""
    f = Flood(b, raise_all=False)
    net = b.bearer(1, two.INTERNET, None, two.IPV4)
    ims = b.bearer(2)
    b.slots[2].hold = {"+EAPNACT=1"}
    r = b.bring_up(ims)
    b.wait(lambda: b.slots[2].held, "activation")
    b.done(b.bring_up(net))
    dev = b.get(net, "Interface")
    b.is_true(device(dev) == b.before[int(dev[5:])], "given back: %s" % device(dev))
    sh("ip", "link", "set", dev, "up", "mtu", "1440")
    sh("ip", "addr", "add", "192.0.2.201/32", "dev", dev)
    now = device(dev)
    b.slots[2].release()
    b.done(r)
    b.is_true(b.get(ims, "Interface") != dev, "the same device")
    b.done(b.take_down(ims))
    pause(0.3)
    f.stop()
    b.is_true(device(dev) == now, "device of the internet: %s, was %s" % (device(dev), now))
    sh("ip", "addr", "flush", "dev", dev)
    sh("ip", "link", "set", dev, "down", "mtu", "1500")
    b.clean()


def internet_with_the_same_identifier(b):
    """Flight mode off: internet and IMS connect at the same moment, and the network gives both the same identifier."""
    def shape(p):
        p.identifier(0x4711)
        if p.kind == "ims":
            Slot.shape(b.slots[1], p)
    b.slots[1].change = shape
    m = b.slots[1]
    net = b.bearer(1, two.INTERNET, None, two.IPV4V6)
    b.done(b.bring_up(net))
    b.done(b.take_down(net))
    for _ in range(3):
        m.hold.add("+EIMSCFG")
        b.desire(True)
        s = b.serve()
        b.wait(lambda: m.held, "first step of IMS")
        r = b.bring_up(net)
        pause(0.3)
        m.release()     # now both AT+EAPNACT=1 are in the queue, the one for IMS first
        b.done(r)
        s.session(2)
        b.is_true(s.now["dev"] == "ccmni%d" % (m.pdn("ims").id % 100), "IMS is on " + s.now["dev"])
        b.is_true(b.get(net, "Interface") == "ccmni%d" % (m.pdn(two.INTERNET).id % 100), "internet is on another device")
        b.none_sent(1, r'AT\+EPDN=\d+,"ifst"')
        b.done(b.take_down(net))
        b.desire(False)
        b.wait(lambda: s.all("stop"), "stop")
        s.send("stopped", s.now["generation"])
        b.gone()


def networkd(b):
    """The real one, as on the phone: it runs, but has no configuration for the net devices of the modem."""
    log = open(b.dir + "/networkd.log", "w")
    # /sys: it waits for udev otherwise, and that does not know the devices of this namespace
    script = "mount -t sysfs -o ro sysfs /sys && mkdir -p /run/systemd/netif && mount -t tmpfs tmpfs /run/systemd/netif && exec /usr/lib/systemd/systemd-networkd"
    b.procs.append(subprocess.Popen(["unshare", "-m", "sh", "-c", script], stdout=log, stderr=subprocess.STDOUT,
                                    env={"PATH": os.environ["PATH"], "DBUS_SYSTEM_BUS_ADDRESS": b.address, "SYSTEMD_LOG_LEVEL": "debug", "SYSTEMD_LOG_TARGET": "console"}))
    owned = GLib.Variant("(s)", ("org.freedesktop.network1",))
    b.wait(lambda: b.dbus("/", "org.freedesktop.DBus", "NameHasOwner", owned, "org.freedesktop.DBus")[0], "networkd on the bus")
    pause(1)

    def text():
        with open(log.name) as f:
            return f.read()
    return b.procs[-1], text


def same_bearer_on_another_device(b):
    """Two SIMs: a bearer comes back on another net device while its first one belongs to the other SIM, and goes again."""
    daemon, text = networkd(b)

    def connect(path, n):
        b.network.last = None
        b.done(b.bring_up(path))
        b.is_true(b.get(path, "Interface") == "ccmni%d" % n, "on %s, not ccmni%d" % (b.get(path, "Interface"), n))

    def in_use(n):      # what the client of that bearer does
        sh("ip", "link", "set", "ccmni%d" % n, "up", "mtu", "1440")
        sh("ip", "addr", "add", "192.0.2.%d/32" % (200 + n), "dev", "ccmni%d" % n)
        sh("ip", "route", "add", "198.51.100.%d" % n, "dev", "ccmni%d" % n)
        return device("ccmni%d" % n)
    net, ims = b.bearer(1, two.INTERNET, None, two.IPV4), b.bearer(2)
    for first, other in ((ims, net), (net, ims)):
        connect(first, 0)
        b.done(b.take_down(first))
        pause(0.5)
        connect(other, 0)
        now = in_use(0)
        connect(first, 1)
        pause(0.5)
        b.is_true(device("ccmni0") == now, "after the connection: %s, was %s" % (device("ccmni0"), now))
        b.done(b.take_down(first))
        pause(1)
        b.is_true(device("ccmni0") == now, "after the end of the other bearer: %s, was %s" % (device("ccmni0"), now))
        b.is_true(b.on(other) and b.get(other, "Interface") == "ccmni0", "the bearer of the other SIM is not on ccmni0")
        b.is_true(not b.on(first) and not b.get(first, "Interface"), "still with a device: %s" % b.get(first, "Interface"))
        sh("ip", "addr", "flush", "dev", "ccmni0")
        sh("ip", "link", "set", "ccmni0", "down", "mtu", "1500")
        b.done(b.take_down(other))
        pause(0.5)
    b.is_true(daemon.poll() is None and "ccmni0" in text(), "networkd does not run")
    b.is_true("ModemManager announces" not in text(), "networkd follows the bearers")


same_bearer_on_another_device.setup = {"system_policy": True}


def used_in_turns(b):
    """The same net device for the internet and for IMS, in both orders: nothing of the one is left for the other."""
    # as NetworkManager leaves a device: its own settings, addresses and routes
    def managed(n):
        for k, v in (("accept_ra", "0"), ("addr_gen_mode", "1")):
            with open("/proc/sys/net/ipv6/conf/ccmni%d/%s" % (n, k), "w") as f:
                f.write(v)
        sh("ip", "link", "set", "ccmni%d" % n, "up", "mtu", "1440")
        sh("ip", "addr", "add", "192.0.2.%d/32" % (200 + n), "dev", "ccmni%d" % n)
        sh("ip", "-6", "addr", "add", "2001:db8:ffff:%d::1/64" % n, "dev", "ccmni%d" % n, "nodad")
        sh("ip", "route", "add", "198.51.100.%d" % n, "dev", "ccmni%d" % n)
    for n in range(8):
        managed(n)
    s, m = b.running()
    n = int(m["dev"][5:])
    d = device(m["dev"])
    b.is_true(len(d["addresses"]) == 2 and d["mtu"] == 1400 and not any("198.51" in r or "ffff" in r for r in d["routes"]), "left from before: %s" % d)
    b.desire(False, wait=False)
    b.wait(lambda: s.all("stop"), "stop")
    s.send("stopped", m["generation"])
    b.wait(lambda: any(x[:2] == ("down", n) for x in b.network.confirmed), "end")
    d = next(x[2] for x in b.network.confirmed if x[:2] == ("down", n))
    # accept_ra as it was, addr_gen_mode of the kernel: 1 can be left from a ModemManager that crashed
    b.is_true(d == {"up": False, "mtu": 1440, "addresses": [], "routes": [], "settings": ["0", "0", "0", "1", "1", "1", b.before[n]["settings"][-1]]},
              "when the modem may use it again: %s" % d)
    # the internet gets that device now
    b.network.last = None
    b.network.used = {i: 0 for i in range(8) if i != n}
    b.internet()
    b.is_true(b.get(b.net, "Interface") == m["dev"], "the test wants the same device")
    managed(n)
    now = device(m["dev"])
    # a bearer for IMS of the other SIM leaves the connected one alone
    b.network.used = {n: b.network.used[n]}
    s, m2 = b.running(2)
    b.is_true(m2["dev"] != m["dev"] and device(m["dev"]) == now, "device of the internet: %s, was %s" % (device(m["dev"]), now))


def only_ipv4(b):
    b.slots[1].family = 4
    s, m = b.running()
    b.is_true(m["address"].startswith("192.0.2.") and m["pcscf"] == PCSCF4, "session: %s" % m)
    b.is_true(device(m["dev"])["addresses"][:1] == [m["address"]], "device: %s" % device(m["dev"]))
    b.desire(False, wait=False)
    b.wait(lambda: s.all("stop"), "stop")
    s.send("stopped", m["generation"])
    b.gone()


def network_service(b):
    """LTE comes and goes: the service is told, the bearer stays; other changes are no message."""
    s, m = b.running()
    s.send("net", m["generation"], id=7)
    b.wait(lambda: s.all("net"), "answer")
    b.is_true((s.all("net")[0]["id"], s.all("net")[0]["service"]) == ("7", "yes"), "net: %s" % s.all("net"))
    b.slots[1].register(1)
    pause(1)
    b.is_true(len(s.all("net")) == 1, "not asked for: %s" % s.all("net"))
    b.slots[1].register(2, 0)
    b.wait(lambda: len(s.all("net")) == 2, "net")
    b.slots[1].register(1)
    b.wait(lambda: len(s.all("net")) == 3, "net")
    b.is_true([(x["id"], x["service"]) for x in s.all("net")[1:]] == [("0", "no"), ("0", "yes")], "net: %s" % s.all("net"))
    b.is_true(b.ims_pdn() and b.activations() == 1 and not s.all("stop"), "bearer")


def network_cell(b):
    """The serving cell is in the session and in each answer, also with the location interface off; another cell alone is no message."""
    s, m = b.running()
    b.dbus(b.path, MM + ".Modem.Location", "Setup", GLib.Variant("(ub)", (0, False)))
    cell = lambda x: tuple(x.get(k) for k in ("access", "plmn", "tac", "cell"))
    b.is_true(cell(m) == ("lte-fdd", "00101", "0001", "000abcd"), "session: %s" % (cell(m),))
    for r in "+CREG", "+CGREG", "+CEREG":
        b.slots[1].urc('%s: 1,"00A2","0123ABCF",7' % r)
    pause(1)
    b.is_true(not s.all("net"), "not asked for: %s" % s.all("net"))
    s.send("net", m["generation"], id=7)
    b.wait(lambda: s.all("net"), "answer")
    b.is_true(cell(s.all("net")[0]) == ("lte-fdd", "00101", "00a2", "123abcf"), "net: %s" % s.all("net"))
    b.slots[1].register(2, 0)
    b.wait(lambda: len(s.all("net")) == 2, "net")
    b.is_true(cell(s.all("net")[1]) == (None,) * 4, "without LTE: %s" % s.all("net"))


def not_at_home(b):
    """Not on LTE, or in the network of another provider: no bearer."""
    b.slots[1].register(1, 2)
    pause(0.5)
    b.desire(True)
    b.serve()
    b.shows("no", "no-network")
    b.slots[1].register(5)
    pause(1)
    b.shows("no", "no-network")
    b.is_true(not b.activations(), "bearer: %s" % b.sent(1, r"AT\+EAPN"))
    b.slots[1].register(1)
    b.services[0].session()


def service_absent(b):
    """Installed but not running: no bearer until it connects; gone: the bearer stays and the session is the same."""
    b.desire(True)
    b.shows("no", "not-supported")
    pause(2)
    b.is_true(not b.activations(), "bearer without the service")
    s = b.serve()
    m = s.session()
    s.status("yes", "yes", until=later())
    b.shows("yes", "none")
    s.close()
    b.shows("unknown", "unknown", voice="unknown")
    pause(3)
    b.is_true(b.ims_pdn() and device(m["dev"])["up"], "bearer")
    s = b.serve()
    b.is_true(s.session(3) == m, "session: %s, before %s" % (s.now, m))
    b.shows("pending", "none")
    b.is_true(b.activations() == 1, "bearer connected again")


def service_gone_at_stop(b):
    s, m = b.running()
    b.desire(False, wait=False)
    b.wait(lambda: s.all("stop"), "stop")
    s.close()
    b.gone(seconds=1.5)


def other_version(b):
    b.desire(True)
    s = b.serve(version=2)
    b.wait(lambda: not s.open, "end of the connection")
    b.is_true([(x["type"], x.get("reason")) for x in s.got] == [("refuse", "version-mismatch")], "got %s" % s.got)
    b.shows("no", "version-mismatch")
    b.is_true(not b.activations(), "bearer")
    b.serve().session()     # updated


def strangers(b):
    """Another account, a second connection, one that says nothing."""
    b.desire(True)
    b.wait(lambda: os.path.exists(b.channel + "/sim1"), "socket")
    os.chmod(b.channel, 0o2755)
    os.chmod(b.channel + "/sim1", 0o666)
    s = b.serve(uid=2901)
    b.wait(lambda: not s.open, "end of the connection of another account")
    b.is_true(not s.got, "told %s" % s.got)
    s = b.serve()
    m = s.session()
    s2 = b.serve()
    b.wait(lambda: not s2.open, "end of the second connection")
    b.is_true([(x["type"], x.get("reason")) for x in s2.got] == [("refuse", "busy")], "got %s" % s2.got)
    s.send("net", m["generation"], id=1)
    b.wait(lambda: s.all("net"), "answer to the first one")
    s.close()
    pause(0.3)
    s = b.serve(hello=False)
    b.wait(lambda: not s.open, "end of the silent connection", 7)
    b.is_true(not s.got, "told %s" % s.got)


def malformed(b):
    """Everything that is not a message of the channel ends the connection, and only that."""
    b.running()
    g = b.services[0].now["generation"]
    head = "imsd-modem 1 %s 1 " + str(g) + "\n"
    first = b.services[0]
    for text in ("x", "imsd-modem 1 net 1\n", "imsd-modem 1 net 2 %d\nid=1\n" % g, "http 1 net 1 %d\nid=1\n" % g, head % "net", (head % "net")[:-1],
                 head % "net" + "id=0\n", head % "net" + "id=x\n", head % "net" + "id=1\nid=2\n", head % "net" + "id\n", head % "other",
                 head % "aka" + "id=1\napp=usim\nrand=%s\nautn=%s\n" % (RAND[2:], AUTN), head % "aka" + 'id=1\napp=usim\nrand=%s"\nautn=%s\n' % (RAND[1:], AUTN),
                 head % "aka" + "id=1\napp=sim\nrand=%s\nautn=%s\n" % (RAND, AUTN), head % "status" + "registration=maybe\nvoice=no\nreason=none\nuntil=0\n",
                 head % "status" + "registration=yes\nvoice=pending\nreason=none\nuntil=0\n", head % "net" + "id=1\n" + "x=" + "y" * 5000 + "\n",
                 head % "net" + "id=1\nx=\x01\n", head % "net" + "".join("k%d=1\n" % i for i in range(40))):
        s = first or b.serve()
        first = None
        s.session(3)
        s.raw(text)
        b.wait(lambda: not s.open, "end of the connection after %r" % text[:60])
        b.is_true(not s.all("net") and not s.all("aka-result"), "answered %r: %s" % (text[:60], s.got))
    b.is_true(not b.cards[1].asked and b.activations() == 1, "asked %s, connected %d times" % (b.cards[1].asked, b.activations()))


def old_generation(b):
    """Messages of a generation that is over are dropped."""
    s, m = b.running()
    s.ask(1, generation=m["generation"] - 1)
    s.send("net", m["generation"] - 1, id=5)
    s.now = {**m, "generation": m["generation"] - 1}
    s.status("yes", "yes", until=1)
    s.send("stopped", m["generation"] - 1)
    pause(1)
    b.is_true(not s.all("aka-result") and not s.all("net") and not b.cards[1].asked and b.ims_pdn(), "answered: %s" % s.got)
    b.shows("pending", "none")


def card_answers(b):
    """Each kind of answer of the card, and the command for it."""
    s, m = b.running()
    c = b.cards[1]
    c.channel = 5
    c.rest = c.usual
    c.answers = [c.usual, "DC0E%s9000" % AUTS, "9862", "6985", "6135", "+CME ERROR: 14", "+CME ERROR: 11", "DB08%s10%s9000" % (RES, CK)]
    want = [{"result": "ok", "res": RES, "ck": CK, "ik": IK}, {"result": "sync", "auts": AUTS}, {"result": "mac"}, {"result": "refused"},
            {"result": "ok", "res": RES, "ck": CK, "ik": IK}, {"result": "busy"}, {"result": "locked"}, {"result": "error"}]
    for i, w in enumerate(want, 1):
        s.ask(i)
        a = s.answer(i)
        b.is_true({k: v for k, v in a.items() if k not in ("type", "generation", "id")} == w, "expected %s, got %s" % (w, a))
    # channel 5: class byte 41
    b.is_true(c.asked[0] == (5, ("418800812210%s10%s00" % (RAND, AUTN)).upper()) or c.asked[0][1].lower() == ("418800812210%s10%s00" % (RAND, AUTN)).lower(),
              "command: %s" % (c.asked[0],))
    b.is_true(c.asked[5] == (5, "41C0000035"), "rest: %s" % (c.asked[5],))
    s.ask(20, app="isim")
    b.is_true(s.answer(20)["result"] == "no-app", "ISIM")
    c.channel = 255
    s.ask(21)
    b.is_true(s.answer(21)["result"] == "no-app", "no USIM")
    b.is_true(s.open and b.ims_pdn(), "session")


def card_one_at_a_time(b):
    s, m = b.running()
    b.cards[1].answers = [(1, b.cards[1].usual)]
    s.ask(1)
    s.ask(2)
    b.is_true(s.answer(2)["result"] == "busy" and s.answer(1)["result"] == "ok" and len(b.cards[1].asked) == 1, "answers: %s" % s.got)


def card_silent(b):
    """No answer to AUTHENTICATE, and the channel refuses everything after it: only IMS ends, with pauses between the attempts."""
    b.internet()
    s, m = b.running()
    b.cards[1].answers = [None]
    start = time.monotonic()
    s.ask(1)
    pause(1)
    for i in range(3):          # meanwhile the modem is as useful as ever
        b.main_channel()
    b.is_true(s.answer(1, 11)["result"] == "timeout", "answer")
    b.is_true(9 < time.monotonic() - start < 11.5, "after %.1f s" % (time.monotonic() - start))
    b.wait(lambda: s.all("stop"), "stop", 5)
    b.is_true((s.all("stop")[0]["reason"], s.all("stop")[0]["network"]) == ("sim-locked", "yes"), "stop: %s" % s.all("stop"))
    s.send("stopped", m["generation"])
    b.gone()
    b.shows("no", "error")
    b.main_channel()
    n = b.activations()
    b.wait(lambda: b.cards[1].commands[-1] == "AT+ESIMAPP=1,0" and len(b.cards[1].commands) == 5, "the next check of the card", 35)
    pause(1)
    b.is_true(b.activations() == n and len(b.cards[1].asked) == 1, "bearer for a card that does not answer")
    b.use(1)
    b.is_true(b.prop(b.path, MM + ".Modem", "State") >= 8, "modem state")


def card_late(b):
    """The answer comes after the time limit: dropped, never taken for the one to another question."""
    s, m = b.running()
    other = "DB08%s10%s10%s9000" % ("f1" * 8, "f2" * 16, "f3" * 16)
    b.cards[1].answers = [(12, other), b.cards[1].usual]
    s.ask(1)
    b.is_true(s.answer(1, 11)["result"] == "timeout", "answer")
    # until then the channel refuses the check: the attempt is over
    b.wait(lambda: s.all("stop"), "stop", 5)
    s.send("stopped", m["generation"])
    b.gone()
    s.session(40, 2)
    s.ask(2)
    a = s.answer(2)
    b.is_true((a["result"], a["res"], a["ck"], a["ik"]) == ("ok", RES, CK, IK), "answer: %s" % a)
    b.is_true(len(s.all("aka-result")) == 2, "answers: %s" % s.all("aka-result"))
    b.secrets.append("f2" * 16)


def card_late_during_check(b):
    """A modem that takes the check and answers both, one after the other."""
    s, m = b.running()
    c = b.cards[1]
    other = "DB08%s10%s10%s9000" % ("f1" * 8, "f2" * 16, "f3" * 16)
    command = c.command
    held = []

    def queued(ch, line):
        if held is not None and "CGLA" in line and not c.asked:
            c.asked.append((0, line))
            held.append(line)
            c.log("-> %s (no answer yet)" % line)
        elif held:
            held.clear()
            c.log("-> %s (after the late answer)" % line)
            c.apdu(other)
            GLib.timeout_add(300, lambda: command(ch, line) and False)
        else:
            command(ch, line)
    c.command = queued
    s.ask(1)
    b.is_true(s.answer(1, 11)["result"] == "timeout", "answer")
    pause(3)
    s.ask(2)
    a = s.answer(2)
    b.is_true((a["result"], a.get("ck")) == ("ok", CK), "answer: %s" % a)
    b.is_true(not s.all("stop"), "stop although the card answers")


def card_dead(b):
    """No answer to the check: no bearer, and the modem is not given up for it."""
    b.internet()
    c = b.cards[1]
    c.command = lambda _ch, line: c.commands.append(line)
    b.desire(True)
    s = b.serve()
    b.shows("no", "error", seconds=8)
    b.is_true(not b.activations() and not s.all("session"), "bearer")
    # each change of the network brings another attempt
    for i in range(8):
        b.slots[1].register(2, 0)
        pause(0.3)
        b.slots[1].register(1)
        pause(9)
    pause(4)
    b.main_channel()
    b.is_true(3 <= len(c.commands) <= 5, "%d commands" % len(c.commands))


def call_on_other_sim(b):
    """The wish waits for the end of a call of the other SIM, and a running registration is left alone during it."""
    s, m = b.running(1)
    b.use(2)
    c = b.slots[2].call_in(calls.A)
    b.wait(lambda: b.prop(b.modems[2], MM + ".Modem.Voice", "Calls"), "call")
    n = {x: len(b.slots[x].commands) for x in (1, 2)}
    b.desire(False, 1)
    b.shows("pending", "none", 1, pending=True)
    pause(1)
    b.is_true(not s.all("stop") and b.ims_pdn(1), "taken down during the call")
    b.slots[2].end(c, 16)
    b.wait(lambda: s.all("stop"), "stop after the call")
    s.send("stopped", m["generation"])
    b.gone()
    b.shows("no", "none", 1, pending=False)
    # on: the same
    c = b.slots[2].call_in(calls.A)
    pause(0.5)
    b.desire(True, 1)
    b.shows("no", "none", 1, pending=True)
    pause(1)
    b.is_true(b.activations() == 1, "bearer during the call")
    b.slots[2].end(c, 16)
    s = b.serve()
    s.session()
    b.is_true(b.activations() == 2, "bearer after the call")


def call_before_service(b):
    """The service comes during a call of the other SIM: the bearer waits."""
    b.desire(True)
    c = b.slots[2].call_in(calls.A)
    b.wait(lambda: b.prop(b.modems[2], MM + ".Modem.Voice", "Calls"), "call")
    s = b.serve()
    pause(2)
    b.is_true(not b.activations(), "bearer during the call")
    b.shows("pending", "none")
    b.slots[2].end(c, 16)
    s.session()


def quick_changes(b):
    """On and off faster than the bearer comes and goes."""
    b.internet()
    b.desire(True)
    s = b.serve()
    b.wait(lambda: b.activations(), "activation", 10)
    b.desire(False)
    b.wait(lambda: not b.ims_pdn(), "end of the PDN", 10)
    pause(0.5)
    b.clean()
    for i in range(4):
        b.desire(True, wait=False)
        pause(0.05 * i)
        b.desire(False, wait=False)
        pause(0.05)
    b.desire(True)
    b.serve().session(20)


def client_deletes_bearer(b):
    s, m = b.running()
    b.use(1)
    path = next(p for p in b.prop(b.path, MM + ".Modem", "Bearers"))
    b.request(b.path, MM + ".Modem", "DeleteBearer", GLib.Variant("(o)", (path,)))
    b.wait(lambda: s.all("stop"), "stop", 5)
    b.wait(lambda: not b.ims_pdn(), "end of the PDN")
    pause(0.3)
    b.clean()
    s.session(35, 2)


def without_model(b):
    """No interface, no socket, not a single command more."""
    nothing(b)


def without_service(b):
    nothing(b)


def without_card_channel(b):
    nothing(b)


without_model.setup = {"model": False}
without_service.setup = {"service_installed": False}
without_card_channel.setup = {"card_channels": ()}


def nothing(b):
    b.internet()
    try:
        b.ims()
    except GLib.Error:
        pass
    else:
        raise Failed("interface")
    pause(1)
    b.is_true(not b.service_installed or not os.listdir(b.channel), "socket")
    b.is_true(not any(c.commands for c in b.cards.values()) and not b.activations(), "commands")


def without_wish(b):
    """The interface is there, and that is all."""
    b.internet()
    b.shows("no", "none")
    pause(1)
    b.is_true(not os.listdir(b.channel) and not b.cards[1].commands and not b.activations(), "something was done")


# ==== with the real service ============================================================

def real_registration(b, slot=1):
    """Registered through the bearer with the keys of the card, and deregistered over IPsec before the bearer goes."""
    b.internet()
    b.provider()
    b.desire(True, slot)
    b.daemon(slot)
    reg1, reg2, flow, at = b.registered(slot)
    b.is_true(bench.digest_ok(reg2), "digest")
    b.is_true(imsi(slot) in reg1 and "urn:gsma:imei:00110011-001100" in reg1, "identity: %s" % reg1)
    p = b.ims_pdn(slot)
    n = p.id % 100
    c = b.cards[slot]
    b.is_true([x[1].lower() for x in c.asked] == ["008800812210%s10%s00" % (RAND, AUTN)], "asked: %s" % c.asked)
    # in the clear only the first REGISTER, and nothing by another device
    clear = [q for q in b.wires.sent[n] if q[6] in (6, 17)]
    b.is_true(len(clear) == 1 and any(q[6] == 50 for q in b.wires.sent[n]), "%d packets without ESP" % len(clear))
    b.is_true(not any(b.wires.sent[x] for x in b.wires.sent if x != n), "packets by another device")
    order = []
    r = b.desire(False, slot, wait=False)
    last = b.thread(flow.until, "REGISTER", 5)
    order.append(bool(b.ims_pdn(slot)))
    b.is_true(bench.header(last, "Expires") == "0" and order == [True], "end: %s" % (last or "no REGISTER"))
    flow.send(bench.answer(last, 200, "OK"))
    b.gone(slot)
    b.done(r)
    b.shows("no", "none", slot)
    b.is_true(not sh("ip", "xfrm", "state") + sh("ip", "xfrm", "policy") + sh("ip", "-6", "route", "show", "proto", "211"), "left in the kernel")
    # once more, on another net device
    b.desire(True, slot)
    b.registered(slot)
    b.is_true(b.ims_pdn(slot).id % 100 != n, "the test wants another device")


def real_other_sim(b):
    real_registration(b, 2)


def real_flight_mode(b):
    b.provider()
    b.desire(True)
    b.daemon()
    flow = b.registered()[2]
    b.use(1)
    r = b.request(b.path, MM + ".Modem", "Enable", GLib.Variant("(b)", (False,)))
    last = b.thread(flow.until, "REGISTER", 5)
    b.is_true(bench.header(last, "Expires") == "0", "not deregistered: %s" % last)
    flow.send(bench.answer(last, 200, "OK"))
    b.wait(lambda: r, "Enable", 20)
    b.gone()
    b.done(b.request(b.path, MM + ".Modem", "Enable", GLib.Variant("(b)", (True,))))
    b.registered()


def real_restart(b):
    """The service is killed and started again: the same bearer and session, and the registration goes on."""
    b.provider()
    b.desire(True)
    d = b.daemon()
    _, _, flow, at = b.registered()
    d.kill()
    d.wait()
    b.shows("unknown", "unknown", voice="unknown")
    b.daemon()

    def again():
        f = b.peer.accept(at, 15)
        m = f.until("REGISTER") if f else ""
        if m:
            f.send(b.peer.ok(m, at))
        return m
    b.is_true(b.thread(again), "no REGISTER over the pair that was there")
    b.shows("yes", "none")
    b.is_true(len(b.cards[1].asked) == 1 and b.activations() == 1, "card asked %d times, %d activations" % (len(b.cards[1].asked), b.activations()))


def real_manager_killed(b):
    """ModemManager dies: the service clears up by itself, and the new one starts from the beginning."""
    b.provider()
    b.desire(True)
    b.daemon()
    b.registered()
    b.procs[1].kill()
    b.procs[1].wait()
    pause(3)
    b.is_true(not sh("ip", "xfrm", "state"), "IPsec entries left")
    b.is_true(b.daemons[1].poll() is None, "imsd ended")
    b.procs.pop()
    b.peer.close()      # with what the end left in its queues
    b.provider()
    b.start_manager()
    b.registered()
    b.before = {}       # the settings before the crash are not known any more


def real_sync(b):
    b.provider()
    b.cards[1].answers = ["DC0E%s9000" % AUTS]
    b.desire(True)
    b.daemon()

    def network():
        reg, at, peer = b.peer.first(15)
        b.peer.challenge(reg, at, peer)
        again, at, peer = b.peer.first()
        b.peer.challenge(again, at, peer)
        flow = b.peer.accept(at)
        last = flow.until("REGISTER") if flow else ""
        if last:
            flow.send(b.peer.ok(last, at))
        return again, last
    again, last = b.thread(network, seconds=30)
    b.is_true("auts=" in again and last, "no REGISTER with AUTS: %s" % again)
    b.shows("yes", "none")


def real_wrong_card(b):
    b.provider()
    b.cards[1].usual = "9862"
    b.desire(True)
    b.daemon()

    def network():
        reg, at, peer = b.peer.first(15)
        b.peer.challenge(reg, at, peer)
    b.thread(network)
    b.shows("no", "sim-rejected")
    pause(2)
    b.is_true(b.ims_pdn() and len(b.cards[1].asked) == 1, "asked %s" % b.cards[1].asked)


def real_silent_card(b):
    b.provider()
    b.cards[1].answers = [None]
    b.desire(True)
    b.daemon()

    def network():
        reg, at, peer = b.peer.first(15)
        b.peer.challenge(reg, at, peer)
    b.thread(network)
    for i in range(5):
        b.main_channel()
        pause(1)
    b.wait(lambda: not b.ims_pdn(), "end of the bearer", 20)
    b.gone()
    b.shows("no", "error")
    b.is_true(b.daemons[1].poll() is None, "imsd ended")


over_ims = load("over_ims", os.path.join(HERE, "over_ims.py"))
SCENARIOS = {**over_ims.SCENARIOS, **load("over_wlan", os.path.join(HERE, "over_wlan.py")).SCENARIOS}


def inside(build, name, verbose, keep):
    f = SCENARIOS.get(name) or globals()[name]
    for k, v in getattr(f, "setup", {}).items():
        setattr(Bench, k, v)
    b, error = Bench(build, name, verbose, keep), None
    try:
        b.begin()
        f(b)
        b.end()
    except (Failed, GLib.Error, AttributeError, OSError, KeyError, IndexError) as e:
        error = "%s%s" % ("" if isinstance(e, Failed) else type(e).__name__ + ": ", e)
        b.log("     FAILED " + error)
    finally:
        b.close()
    result = ": " + b.result if hasattr(b, "result") else ""
    print("FAILED %s: %s" % (name, error) if error else "ok     " + name + result, flush=True)
    os._exit(bool(error))       # threads of the network may still wait


def main():
    global bench, IMSD
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("build")
    p.add_argument("--imsd")
    p.add_argument("--bench", help="tests/Bench/bench.py of imsd")
    p.add_argument("-v", action="store_true", help="show the AT traffic")
    p.add_argument("-j", type=int, default=4, help="scenarios at the same time (default 4)")
    p.add_argument("--keep", help="write AT traffic (.at) and log (.mm) of every scenario to this directory")
    p.add_argument("--inside", action="store_true", help=argparse.SUPPRESS)
    p.add_argument("scenario", nargs="*")
    a = p.parse_args()
    if a.inside:
        if a.imsd:
            bench, IMSD = load("bench", a.bench), a.imsd
        return inside(os.path.abspath(a.build), a.scenario[0], a.v, a.keep)
    first = list(globals()).index("session_values")
    names = a.scenario or [n for n, f in list(globals().items())[first:]
                           if n not in ("nothing", "inside", "main", "Flood", "networkd") and callable(f)]
    names = [n for n in names + (list(SCENARIOS) if not a.scenario else []) if a.scenario or not getattr(SCENARIOS.get(n), "setup", {}).get("long")]
    names = [n for n in names if a.imsd or not n.startswith("real_")]
    os.makedirs("/run/netns", exist_ok=True)
    options = [os.path.abspath(a.build), *(["--imsd", os.path.abspath(a.imsd), "--bench", os.path.abspath(a.bench)] if a.imsd else []),
               *(["-v"] if a.v else []), *(["--keep", a.keep] if a.keep else [])]
    script = ('mount -t tmpfs tmpfs /run/netns && ip netns add ue && ip netns add net && ip -n ue link set lo up && '
              'exec ip netns exec ue "$@"')

    def one(name):
        return subprocess.run(["unshare", "-m", "sh", "-c", script, "sh", sys.executable, os.path.abspath(__file__), *options, "--inside", name],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    failed, start = 0, time.monotonic()
    with concurrent.futures.ThreadPoolExecutor(a.j) as pool:
        for r, name in zip(pool.map(one, names), names):
            failed += bool(r.returncode)
            print(r.stdout.strip() or "FAILED %s: %s" % (name, r.returncode), flush=True)
    print("%d of %d failed, %.0f s" % (failed, len(names), time.monotonic() - start))
    return 1 if failed else 0


if __name__ == "__main__":
    signal.signal(signal.SIGINT, signal.SIG_DFL)
    sys.exit(main())
