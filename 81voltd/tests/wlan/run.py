#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests for 81voltd-wlan with a simulated modem, a simulated WLAN and IPsec of the kernel at both ends.

usage: run.py <81voltd-wlan> [-v] [-x]

Only for a virtual machine that is thrown away: it runs as root and changes the network. Needs the kernel modules qrtr, tun,
rmnet, mac80211_hwsim and those of IPsec, and NetworkManager, wpa_supplicant, hostapd, iw, dbus-daemon, bpftool and PyGObject.
All keys and addresses are made up.
"""
import json
import os
import select
import signal
import struct
import subprocess
import sys
import tempfile
import threading
import time

from gi.repository import Gio, GLib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from modem import DSD, WDS, Modem, tlv, u8, u32              # noqa: E402
from packets import TCP, UDP, Packet, tcp, udp          # noqa: E402

VERBOSE = "-v" in sys.argv
FIRST = "-x" in sys.argv        # end with the first failure
MM, IMS = "org.freedesktop.ModemManager1", "io.github.masterxq.ModemManager1.Modem.Ims"
PHONE4, GATEWAY4, PHONE6, GATEWAY6 = "10.9.0.2", "10.9.0.1", "2001:db8:9::2", "2001:db8:9::1"
EPDG4, EPDG6 = "198.51.100.1", "2001:db8:e::1"
INNER6, SERVER6, INNER4, SERVER4 = "2001:db8:5::2", "2001:db8:6::1", "10.77.0.2", "10.78.0.1"
OTHER_EPDG4, OTHER_INNER6, OTHER_INNER4 = "198.51.100.2", "2001:db8:5::3", "10.77.0.3"        # of the other SIM
RESERVED = "/proc/sys/net/ipv4/ip_local_reserved_ports"
MUX = 12
DIRECT, TUNNEL = 0x8020, 0x8021
failed = []


def sh(command, check=True):
    r = subprocess.run(command, shell=True, capture_output=True, text=True)
    if check and r.returncode:
        raise RuntimeError("%s: %s" % (command, r.stderr.strip()))
    return r.stdout


def ap(command):
    return sh("ip netns exec ap " + command)


def wait(condition, what, timeout=15):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if condition():
            return
        time.sleep(0.1)
    raise AssertionError(what)


def expect(condition, what):
    if not condition:
        raise AssertionError(what)


class Manager:
    """ModemManager as far as the service looks at it"""

    XML = """<node><interface name="%s"><property name="VowifiDesired" type="s" access="read"/>
    <property name="VowifiSupported" type="s" access="read"/></interface></node>""" % IMS
    MANAGER = """<node><interface name="org.freedesktop.DBus.ObjectManager"><method name="GetManagedObjects">
    <arg type="a{oa{sa{sv}}}" direction="out"/></method><signal name="InterfacesAdded"><arg type="o"/><arg type="a{sa{sv}}"/></signal>
    <signal name="InterfacesRemoved"><arg type="o"/><arg type="as"/></signal></interface></node>"""

    def __init__(self):
        self.values = {"VowifiDesired": "no", "VowifiSupported": "yes"}
        self.bus = Gio.bus_get_sync(Gio.BusType.SYSTEM)
        self.path = "/org/freedesktop/ModemManager1/Modem/0"
        self.bus.register_object("/org/freedesktop/ModemManager1", Gio.DBusNodeInfo.new_for_xml(self.MANAGER).interfaces[0],
                                 self.call, None, None)
        self.bus.register_object(self.path, Gio.DBusNodeInfo.new_for_xml(self.XML).interfaces[0], None,
                                 lambda c, s, p, i, name: GLib.Variant("s", self.values[name]), None)
        self.own(True)
        threading.Thread(target=GLib.MainLoop().run, daemon=True).start()

    def own(self, on):
        self.bus.call_sync("org.freedesktop.DBus", "/", "org.freedesktop.DBus", "RequestName" if on else "ReleaseName",
                           GLib.Variant("(su)", (MM, 0)) if on else GLib.Variant("(s)", (MM,)), None, 0, -1, None)

    def call(self, _c, _s, _p, _i, _m, _a, invocation):
        invocation.return_value(GLib.Variant("(a{oa{sa{sv}}})", ({self.path: {IMS: {
            k: GLib.Variant("s", v) for k, v in self.values.items()}}},)))

    def set(self, **values):
        self.values.update(values)
        self.bus.emit_signal(None, self.path, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                             GLib.Variant("(sa{sv}as)", (IMS, {k: GLib.Variant("s", v) for k, v in values.items()}, [])))

    def signal(self, name, value):
        self.bus.emit_signal(None, "/org/freedesktop/ModemManager1", "org.freedesktop.DBus.ObjectManager", name, value)

    def add(self, path, **values):
        self.signal("InterfacesAdded", GLib.Variant("(oa{sa{sv}})", (path, {IMS: {
            k: GLib.Variant("s", v) for k, v in values.items()}})))

    def remove(self, path):
        self.signal("InterfacesRemoved", GLib.Variant("(oas)", (path, [IMS])))


class Logind:
    """The inhibitors of the service"""

    XML = """<node><interface name="org.freedesktop.login1.Manager"><method name="Inhibit"><arg type="s" direction="in"/>
    <arg type="s" direction="in"/><arg type="s" direction="in"/><arg type="s" direction="in"/><arg type="h" direction="out"/>
    </method></interface></node>"""

    def __init__(self, bus):
        self.asked, self.held = [], []
        bus.register_object("/org/freedesktop/login1", Gio.DBusNodeInfo.new_for_xml(self.XML).interfaces[0], self.call, None, None)
        bus.call_sync("org.freedesktop.DBus", "/", "org.freedesktop.DBus", "RequestName",
                      GLib.Variant("(su)", ("org.freedesktop.login1", 0)), None, 0, -1, None)

    def call(self, _c, _s, _p, _i, _m, arguments, invocation):
        what, who, _why, mode = arguments.unpack()
        ours, theirs = os.pipe()
        if who == "81voltd-wlan":
            self.asked.append((what, mode))
            self.held.append(ours)
        fds = Gio.UnixFDList.new()
        fds.append(theirs)
        os.close(theirs)
        invocation.return_value_with_unix_fd_list(GLib.Variant("(h)", (0,)), fds)

    def is_held(self):
        """The other end of a pipe that is closed hangs up"""
        poll = select.poll()
        for fd in self.held:
            poll.register(fd, 0)
        return len(poll.poll(0)) < len(self.held)


class Bench:
    def __init__(self, program):
        self.program, self.service = program, None
        self.dir = tempfile.mkdtemp()
        self.log = open(os.path.join(self.dir, "log"), "w+")

    def background(self, *command):
        return subprocess.Popen(command, stdout=self.log, stderr=self.log)

    def set_up(self):
        for module in ("qrtr", "tun"):         # those of IPsec come by themselves
            sh("modprobe " + module)
        sh("modprobe mac80211_hwsim radios=2")
        time.sleep(1)
        phys = sorted(os.listdir("/sys/class/ieee80211"))
        names = [os.listdir("/sys/class/ieee80211/%s/device/net" % p)[0] for p in phys]
        self.wlan = names[0]
        sh("ip link set lo up; ip netns add ap; iw phy %s set netns name ap; ip netns exec ap ip link set lo up" % phys[1])
        for address in (GATEWAY4 + "/24", GATEWAY6 + "/64"):
            ap("ip addr add %s dev %s nodad" % (address, names[1]))
        ap("ip link add op type dummy; ip netns exec ap ip link set op up")
        for address in (EPDG4, OTHER_EPDG4, EPDG6, SERVER4, SERVER6):
            ap("ip addr add %s dev op nodad" % address)
        ap("sysctl -qw net.ipv4.ip_forward=1 net.ipv4.conf.all.rp_filter=0 net.ipv4.conf.default.rp_filter=0")
        with open(self.dir + "/hostapd.conf", "w") as f:
            f.write("interface=%s\nssid=test\nhw_mode=g\nchannel=1\n" % names[1])
        self.background("ip", "netns", "exec", "ap", "hostapd", self.dir + "/hostapd.conf")

        with open(self.dir + "/bus.conf", "w") as f:
            f.write('<busconfig><type>system</type><listen>unix:path=%s/bus</listen><auth>EXTERNAL</auth>'
                    '<policy context="default"><allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/>'
                    '<allow own="*"/></policy></busconfig>' % self.dir)
        sh("dbus-daemon --config-file=%s/bus.conf --fork" % self.dir)
        os.environ["DBUS_SYSTEM_BUS_ADDRESS"] = "unix:path=%s/bus" % self.dir
        self.background("wpa_supplicant", "-u")
        os.makedirs("/run/nm-test/system-connections", exist_ok=True)
        with open("/run/nm-test/system-connections/test.nmconnection", "w") as f:
            f.write("[connection]\nid=test\nuuid=0c3ab5e6-5f0a-4c86-a1c3-6c6a8f0ea201\ntype=wifi\ninterface-name=%s\n"
                    "[wifi]\nssid=test\nmode=infrastructure\n[ipv4]\nmethod=manual\naddress1=%s/24,%s\ndns=%s;\n"
                    "[ipv6]\nmethod=manual\naddress1=%s/64,%s\ndns=%s;\n"
                    % (self.wlan, PHONE4, GATEWAY4, GATEWAY4, PHONE6, GATEWAY6, GATEWAY6))
        os.chmod("/run/nm-test/system-connections/test.nmconnection", 0o600)
        with open("/run/nm-test/nm.conf", "w") as f:
            f.write("[main]\nplugins=keyfile\nno-auto-default=*\nauth-polkit=false\nrc-manager=unmanaged\ndns=none\n"
                    "[keyfile]\npath=/run/nm-test/system-connections\nunmanaged-devices=except:type:wifi\n[connectivity]\nenabled=false\n")
        self.background("NetworkManager", "--no-daemon", "--config=/run/nm-test/nm.conf", "--config-dir=/run/nm-test/none",
                        "--state-file=/run/nm-test/state", "--intern-config=/run/nm-test/intern")
        self.background("ip", "netns", "exec", "ap", sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                        "remote.py"), GATEWAY4, GATEWAY6, EPDG4, OTHER_EPDG4, EPDG6, SERVER4, SERVER6)
        wait(lambda: "100 (connected)" in sh("nmcli -g GENERAL.STATE dev show %s" % self.wlan, False), "no WLAN", 60)
        self.modem = Modem()
        self.manager = Manager()
        self.logind = Logind(self.manager.bus)

    def start(self):
        # with the rights the unit leaves it
        self.service = subprocess.Popen(["setpriv", "--no-new-privs", "--inh-caps=-all",
                                         "--bounding-set=-all,+net_admin,+net_raw,+bpf,+perfmon", self.program,
                                         "--node", str(self.modem.node)], stdout=self.log, stderr=self.log,
                                        env=dict(os.environ, G_MESSAGES_DEBUG="all"))

    def stop(self, sig=signal.SIGTERM):
        self.service.send_signal(sig)
        code = self.service.wait(12)
        self.service = None
        return code

    def traces(self):
        """What the service has set up in the kernel"""
        found = [x["ifname"] for x in json.loads(sh("ip -j link"))
                 if x["ifname"].startswith(("r_rmnet", "ims-wlan"))]
        found += ["state"] * sh("ip xfrm state").count("proto esp") + ["policy"] * sh("ip xfrm policy").count("dir ")
        found += ["rule"] * sh("ip -6 rule").count("ims-wlan")
        found += [p["name"] for p in json.loads(sh("bpftool -j prog")) if p.get("name") in ("modem_to_wlan", "wlan_to_modem", "into_tunnel", "out_of_tunnel")]
        with open(RESERVED) as f:
            found += ["ports"] if "32000" in f.read() else []
        return found


# Parts of the tests

def online(fields):
    """A report about the WLAN with internet and both addresses. They can come one after the other."""
    return fields[0x21] == struct.pack("<I", 2) and 0x10 in fields and 0x11 in fields


def answers(b, mux, packet, match, timeout=3):
    b.modem.forget_packets()
    b.modem.send(mux, packet)
    found = b.modem.wait_packet(mux, lambda p: match(Packet(p)), timeout)
    return found and Packet(found)


def echo(b, mux, source, sport, destination, dport, data, timeout=3):
    """The answer of the other side to a UDP packet of the modem"""
    p = answers(b, mux, udp(source, sport, destination, dport, data),
                lambda p: p.protocol == UDP and p.sport == dport and p.dport == sport and p.source == destination, timeout)
    if p:
        expect(p.good, "wrong checksum")
        expect(p.destination == source, "wrong destination")
    return p.data if p else None


class Tunnel:
    """Keys as the modem hands them out, and the other end of the tunnel"""

    def __init__(self, b, spi, local=PHONE4, remote=EPDG4, port=32012, encryption=0x0C, authentication=0x06, bits=128, long=True,
                 reverse=False, inner=(INNER4, INNER6)):
        self.b, self.local, self.remote, self.port = b, local, remote, port
        self.spi_in, self.spi_out = spi, spi + 1
        size = {0x05: 20, 0x06: 32}[authentication]
        self.enc_in, self.enc_out, self.auth_in, self.auth_out = os.urandom(16), os.urandom(16), os.urandom(size), os.urandom(size)
        self.name = {0x05: "hmac(sha1)", 0x06: "hmac(sha256)"}[authentication]
        self.bits = bits
        family = 6 if ":" in local else 4
        import ipaddress
        packed = [ipaddress.ip_address(a).packed for a in (remote, local)]
        if reverse:
            packed = [a[::-1] for a in packed]
        counted = lambda kind, value: tlv(kind, bytes([len(value)]) + value)
        self.fields = (u32(0x10, self.spi_in) + u32(0x11, self.spi_out) + u32(0x12, 1) + u32(0x13, 1) +
                       b"".join(tlv(0x14 + i, struct.pack("<IB", family, len(a)) + a) for i, a in enumerate(packed)) +
                       u32(0x16, authentication) + counted(0x38 if long else 0x17, self.auth_in) +
                       counted(0x39 if long else 0x18, self.auth_out) + u32(0x19, encryption) + counted(0x1A, self.enc_in) +
                       counted(0x1B, self.enc_out) + u8(0x1D, 1 if port else 0) +
                       (tlv(0x3A, struct.pack(">H", port)) if port else b""))
        encap = lambda a, c: "encap espinudp %d %d 0.0.0.0" % (a, c) if port else ""
        for source, destination, spi, enc, auth, e in (
                (remote, local, self.spi_in, self.enc_in, self.auth_in, encap(4500, port)),
                (local, remote, self.spi_out, self.enc_out, self.auth_out, encap(port, 4500))):
            ap("ip xfrm state add src %s dst %s proto esp spi %d mode tunnel enc 'cbc(aes)' 0x%s auth-trunc '%s' 0x%s %d "
               "flag af-unspec %s" % (source, destination, spi, enc.hex(), self.name, auth.hex(), bits, e))
        for prefix in ("%s/32" % inner[0], "%s/128" % inner[1]):
            for direction, a, c in (("out dst", remote, local), ("in src", local, remote)):
                ap("ip xfrm policy update dir %s %s tmpl src %s dst %s proto esp mode tunnel" % (direction, prefix, a, c))
        ap("ip route replace %s via %s" % (inner[0], PHONE4))
        ap("ip -6 route replace %s via %s" % (inner[1], PHONE6))

    def close(self):
        ap("ip xfrm state deleteall")
        ap("ip xfrm policy deleteall")


def on(b):
    b.modem.requests.clear()
    b.manager.set(VowifiDesired="yes")
    b.modem.wait_request(DSD, 0x20, match=online)


def off(b):
    b.manager.set(VowifiDesired="no")
    wait(lambda: not b.traces(), "something is left: %s" % b.traces(), 10)


# Tests, one after the other

def test_nothing_without_wish(b):
    b.modem.requests.clear()
    b.start()
    time.sleep(3)
    expect(not b.modem.requests, "the modem got messages")
    expect(not b.traces(), "traces: %s" % b.traces())


def test_tells_the_modem(b):
    since = b.modem.mark()
    b.manager.set(VowifiDesired="yes")
    _, first = b.modem.wait_request(DSD, 0x20, since, match=lambda f: f[0x21] == struct.pack("<I", 1))
    expect(first[0x10] == bytes([2, 0, 9, 10]), "wrong IPv4 address")
    expect(first[0x11][16] == 64 and first[0x11][:2] == b"\x20\x01", "wrong IPv6 address")
    expect(first[0x13] == bytes([1, 0, 9, 10]) and first[0x15][:2] == b"\x20\x01", "wrong name servers")
    expect(first[0x1B] == b"\4test" and first[0x1C] == struct.pack("<H", 2412), "wrong network")
    _, second = b.modem.wait_request(DSD, 0x20, since, match=online)
    expect(second[1] == first[1] and len(first[1]) == 6, "wrong access point")
    binds = [f[1][0] for s, _, m, f in b.modem.requests if s == DSD and m == 0x27]
    expect(sorted(binds) == [1, 2], "not bound to both SIMs")
    order = [m for s, _, m, f in b.modem.requests if (s, m) in ((WDS, 0x8D), (DSD, 0x20))]
    expect(order.index(0x20) == 18, "the WLAN was reported before the channels were there: %s" % order)
    muxes = sorted((c["mux"], c["family"]) for c in b.modem.clients.values() if c.get("reversed"))
    expect(muxes == [(m, f) for m in range(12, 21) for f in (4, 6)], "wrong channels: %s" % muxes)


def test_quality(b):
    peer, _ = b.modem.wait_request(DSD, 0x27, match=lambda f: f[1][0] == 2)
    since = b.modem.mark()
    b.modem.indicate(DSD, peer, 0x45, u32(1, 18) + tlv(0x10, struct.pack("<h", -80)) + tlv(0x11, struct.pack("<h", -85)))
    who, f = b.modem.wait_request(DSD, 0x43, since, 3)
    expect(who == peer and f[1] == struct.pack("<I", 18) and f[0x10] == bytes(4), "wrong answer")
    since = b.modem.mark()
    b.modem.indicate(DSD, peer, 0x45, u32(1, 19) + tlv(0x10, struct.pack("<h", -1)) + tlv(0x11, struct.pack("<h", -2)))
    b.modem.wait_request(DSD, 0x43, since, 12, lambda f: f[1] == struct.pack("<I", 19) and f[0x10] == b"\1\0\0\0" and 0x11 in f)
    since = b.modem.mark()
    b.modem.indicate(DSD, peer, 0x3F, tlv(1, struct.pack("<Q", 1 << 32 | 1 << 3)))
    for profile in 4, 36:
        b.modem.wait_request(DSD, 0x43, since, 3, lambda f: f[1] == struct.pack("<I", profile))
    b.modem.indicate(DSD, peer, 0x3F, tlv(1, bytes(8)))
    time.sleep(1)
    since = b.modem.mark()
    b.modem.indicate(DSD, peer, 0x41, u8(1, 1))
    expect(b.modem.wait_request(DSD, 0x42, since, 3)[1][1] == b"\1\0\0\0", "keepalive accepted")
    b.modem.indicate(DSD, peer, 0x39, u32(1, 7))
    expect(b.modem.wait_request(DSD, 0x3B, since, 3)[1] == {1: b"\7\0\0\0", 2: b"\1\0\0\0"}, "wrong answer to a measurement")
    time.sleep(11)
    expect(not [1 for s, _, m, f in b.modem.requests[since:] if m == 0x43], "reports that nobody wants")


def test_direct(b):
    expect(b.modem.connection(MUX, 4, True, 1), "not set up")
    expect(b.modem.connection(MUX, 6, True, 2), "not set up")
    for source, name_server, gateway in ((PHONE4, GATEWAY4, EPDG4), (PHONE6, GATEWAY6, EPDG6)):
        expect(echo(b, MUX, source, 32100, name_server, 53, b"question") == b"question", "no name server")
        expect(echo(b, MUX, source, 32012, gateway, 500, b"init") == b"init", "no IKE on port 500")
        expect(echo(b, MUX, source, 32012, gateway, 4500, bytes(4) + b"auth") == bytes(4) + b"auth", "no IKE on port 4500")
    # not from another address, nor to a port the modem has not used
    b.modem.forget_packets()
    b.modem.send(MUX, udp("10.9.0.77", 32100, GATEWAY4, 53, b"stranger"))
    ap("bash -c 'echo x > /dev/udp/%s/32555'" % PHONE4)
    expect(b.modem.wait_packet(MUX, lambda p: True, 1) is None, "a packet that is not for the modem")
    # the phone itself still has its connections
    expect(sh("ping -c1 -W2 %s" % GATEWAY4), "no ping")


def test_large_answer(b):
    for source, gateway, size in ((PHONE4, EPDG4, 4000), (PHONE6, EPDG6, 4000)):
        b.modem.forget_packets()
        b.modem.send(MUX, udp(source, 32012, gateway, 500, b"big %d" % size))
        time.sleep(1)
        parts = [Packet(p) for m, p in list(b.modem.packets)]
        parts = [p for p in parts if p.source == gateway]
        got = sum(len(p.payload) for p in parts)
        expect(len(parts) == 3 and got == size + 8, "%d fragments, %d bytes" % (len(parts), got))


def check_inside(b, mux=MUX + 1, size=1000, inner=(INNER4, INNER6)):
    text = b"INVITE" + b"x" * size
    return (echo(b, mux, inner[1], 40000, SERVER6, 5060, text) == text and
            echo(b, mux, inner[0], 40000, SERVER4, 5060, text) == text)


def tunnel_up(b, tunnel, transaction, mux=MUX + 1, families=(6, 4)):
    b.modem.keys[mux] = tunnel.fields
    for i, family in enumerate(families):
        expect(b.modem.connection(mux, family, True, transaction + i, TUNNEL), "tunnel not set up")


def test_tunnel_in_udp(b):
    tunnel_up(b, Tunnel(b, 0x1000), 10)
    expect(check_inside(b), "nothing through the tunnel")
    expect("espinudp sport 32012 dport 4500" in sh("ip xfrm state"), "not in UDP")
    expect(sh("ip xfrm state").count("proto esp") == 2, "wrong number of states")
    # IKE on the same port
    expect(echo(b, MUX, PHONE4, 32012, EPDG4, 4500, bytes(4) + b"rekey") == bytes(4) + b"rekey", "no IKE next to ESP")
    # The rest of the phone does not use the tunnel
    expect(SERVER6 not in sh("ip -6 route get %s 2>&1 | grep ims-wlan" % SERVER6, False), "the phone uses the tunnel")
    # What stays on a link does not go in
    before = sh("ip -s xfrm state list src %s" % PHONE4)
    b.modem.send(MUX + 1, udp("fe80::1", 1, "ff02::2", 2, b"solicitation"))
    time.sleep(0.3)
    count = lambda text: [line for line in text.splitlines() if "(bytes)" in line and "(packets)" in line]
    expect(count(before) == count(sh("ip -s xfrm state list src %s" % PHONE4)), "a link local packet in the tunnel")


def test_keeps_awake(b):
    """After a packet out of the tunnel, not after one into it"""
    wait(lambda: not b.logind.is_held(), "the phone never sleeps again", 13)
    ap("ip route add blackhole 10.79.0.0/24")
    b.logind.asked.clear()
    b.modem.send(MUX + 1, udp(INNER4, 40000, "10.79.0.1", 5060, b"nobody answers"))
    time.sleep(0.5)
    expect(not b.logind.asked, "awake for a packet of its own")
    expect(check_inside(b), "nothing through the tunnel")
    wait(b.logind.is_held, "not kept awake", 2)
    time.sleep(6)
    expect(check_inside(b), "nothing through the tunnel")
    time.sleep(6)
    expect(b.logind.is_held(), "not longer awake for another packet")
    expect(b.logind.asked == [("sleep", "block")], "asked for %s" % b.logind.asked)
    wait(lambda: not b.logind.is_held(), "the phone never sleeps again", 6)


def test_segment_size(b):
    for inner, server, limit in ((INNER6, SERVER6, 1220), (INNER4, SERVER4, 1240)):
        match = lambda p: p.protocol == TCP and p.dport == 40001 and p.source == server
        p = answers(b, MUX + 1, tcp(inner, 40001, server, 5060, 1000, mss=1400), match)
        expect(p, "no TCP")
        expect(p.good, "wrong checksum")
        expect(p.mss() == limit, "%s: %s bytes towards the modem" % (inner, p.mss()))
        # the server tells what it has got
        p = answers(b, MUX + 1, tcp(inner, 40001, server, 5060, 1001, p.sequence() + 1), lambda p: match(p) and p.text())
        expect(p and p.text() == b"%d" % limit, "%s: %s bytes towards the network" % (inner, p and p.text()))


def test_large_inside(b):
    text = b"x" * 1352
    expect(echo(b, MUX + 1, INNER6, 40002, SERVER6, 5060, text) == text, "1400 bytes do not get through")


def test_new_keys(b):
    b.new = Tunnel(b, 0x2000)
    tunnel_up(b, b.new, 20, families=(6,))
    expect(check_inside(b), "nothing with the new keys")
    expect(sh("ip xfrm state").count("proto esp") == 3, "previous keys are gone already")
    wait(lambda: sh("ip xfrm state").count("proto esp") == 2, "previous keys stay", 13)
    expect(check_inside(b), "nothing after the previous keys are gone")


def test_devices_removed(b):
    """As ModemManager does before its first mobile data connection"""
    b.modem.multiplexed = False
    b.modem.requests.clear()
    sh("ip link del r_rmnet_data3")
    wait(lambda: not b.traces() or b.traces().count("wlan_to_modem") == 1 and len(b.traces()) <= 5, "not taken down", 3)
    b.modem.multiplexed = True
    b.modem.wait_request(DSD, 0x20)
    wait(lambda: len([x for x in b.traces() if x.startswith("r_rmnet")]) == 9, "devices not back")
    expect(echo(b, MUX, PHONE4, 32100, GATEWAY4, 53, b"again") == b"again", "no direct connection")
    expect(check_inside(b), "no tunnel")


def test_wlan_gone(b):
    b.modem.requests.clear()
    sh("nmcli dev disconnect " + b.wlan)
    b.modem.wait_request(DSD, 0x20, match=lambda f: f[0x21] == bytes(4))
    b.modem.wait_request(DSD, 0x21)
    wait(lambda: not [x for x in b.traces() if x in ("state", "policy", "rule")], "tunnel still there")
    expect(b.modem.connection(MUX, 4, True, 30) is False, "a connection without a WLAN")
    b.modem.connection(MUX, 4, False, 31)
    b.modem.connection(MUX, 6, False, 32)
    for family in 4, 6:
        b.modem.connection(MUX + 1, family, False, 33)
    b.new.close()
    b.modem.requests.clear()
    sh("nmcli con up test")
    b.modem.wait_request(DSD, 0x20, match=online)
    expect(b.modem.connection(MUX, 4, True, 34), "not set up again")
    expect(echo(b, MUX, PHONE4, 32100, GATEWAY4, 53, b"back") == b"back", "no direct connection")


def test_tunnel_variants(b):
    for i, options in enumerate((dict(port=0), dict(local=PHONE6, remote=EPDG6, port=0), dict(local=PHONE6, remote=EPDG6),
                                 dict(authentication=0x05, bits=96, long=False), dict(reverse=True))):
        tunnel = Tunnel(b, 0x3000 + 16 * i, **options)
        tunnel_up(b, tunnel, 40 + 2 * i)
        expect(check_inside(b), "nothing through the tunnel: %s" % options)
        for family in 4, 6:
            b.modem.connection(MUX + 1, family, False, 0)
        wait(lambda: not [x for x in b.traces() if x in ("state", "policy", "rule", "tunnel") and x != "tunnel"],
             "left after the end: %s" % options, 3)
        tunnel.close()


def test_bad_keys(b):
    good = Tunnel(b, 0x4000)
    for what, fields in (("unknown algorithm", good.fields.replace(u32(0x19, 0x0C), u32(0x19, 0x63))),
                         ("another address", good.fields.replace(bytes([10, 9, 0, 2]), bytes([10, 9, 0, 3]))),
                         ("cut off", good.fields[:60]), ("nothing", b"")):
        b.modem.keys[MUX + 1] = fields
        expect(b.modem.connection(MUX + 1, 6, True, 60, TUNNEL) is False, "accepted: " + what)
        expect("state" not in b.traces(), "states: " + what)
    b.modem.keys[MUX + 1] = good.fields
    expect(b.modem.connection(MUX + 1, 6, True, 61, TUNNEL), "not set up afterwards")
    b.modem.connection(MUX + 1, 6, False, 0)
    good.close()


def test_two_channels(b):
    """Two connections of the modem over the WLAN at the same time, as with two SIMs"""
    expect(b.modem.connection(MUX + 4, 4, True, 70), "not set up")
    for i in range(3):
        for mux, port in ((MUX, 32200), (MUX + 4, 32300)):
            expect(echo(b, mux, PHONE4, port, GATEWAY4, 53, b"two") == b"two", "answer on the wrong channel")


def test_two_tunnels(b):
    """Of two SIMs, from the same port to two gateways"""
    other = (OTHER_INNER4, OTHER_INNER6)
    first, second = Tunnel(b, 0x4800), Tunnel(b, 0x4900, remote=OTHER_EPDG4, inner=other)
    tunnel_up(b, first, 72)
    tunnel_up(b, second, 74, mux=MUX + 2)
    for i in range(2):
        expect(check_inside(b) and check_inside(b, MUX + 2, inner=other), "nothing through one of two tunnels")
    for family in 4, 6:
        b.modem.connection(MUX + 1, family, False, 0)
    wait(lambda: sh("ip xfrm state").count("proto esp") == 2, "wrong number of states")
    expect(check_inside(b, MUX + 2, inner=other), "the second tunnel ends with the first")
    tunnel_up(b, first, 76)
    expect(check_inside(b) and check_inside(b, MUX + 2, inner=other), "nothing after the first one is back")
    for mux in MUX + 1, MUX + 2:
        for family in 4, 6:
            b.modem.connection(mux, family, False, 0)
    first.close()


def test_manager_restart(b):
    """The wish goes for a moment with ModemManager, the connections stay"""
    b.modem.requests.clear()
    b.manager.own(False)
    time.sleep(3)
    b.manager.own(True)
    time.sleep(2)
    expect(not [1 for s, _, m, f in b.modem.requests if m in (0x20, 0x21)], "the modem has been told")
    expect(echo(b, MUX, PHONE4, 32100, GATEWAY4, 53, b"still") == b"still", "connection lost")


def test_modem_object_made_anew(b):
    """As for a setting that needs it. The object of a second SIM card, without the wish, stays."""
    b.modem.requests.clear()
    second = b.manager.path + "1"
    b.manager.add(second, VowifiDesired="no", VowifiSupported="yes")
    b.manager.remove(b.manager.path)
    time.sleep(1)
    b.manager.add(b.manager.path, VowifiDesired="unknown", VowifiSupported="unknown")
    time.sleep(1)
    b.manager.set(VowifiDesired="yes", VowifiSupported="yes")
    time.sleep(3)
    expect(not [1 for s, _, m, f in b.modem.requests if m in (0x20, 0x21)], "the modem has been told")
    b.manager.remove(second)


def test_modem_restart(b):
    b.modem.requests.clear()
    b.modem.stop_services()
    wait(lambda: not b.traces(), "something is left", 5)
    for service in (WDS, 26, DSD):
        b.modem.start_service(service)
    b.modem.wait_request(DSD, 0x20, match=online)
    expect(b.modem.connection(MUX, 4, True, 80), "not set up")


def test_off(b):
    b.modem.requests.clear()
    off(b)
    b.modem.wait_request(DSD, 0x20, match=lambda f: f[0x21] == bytes(4))
    b.modem.wait_request(DSD, 0x21)
    expect(not b.modem.clients, "clients are left in the modem")


def test_unsupported(b):
    b.modem.requests.clear()
    b.manager.set(VowifiDesired="yes", VowifiSupported="no")
    time.sleep(1.5)
    expect(not b.modem.requests, "on although the provider does not have it")
    b.manager.set(VowifiDesired="no", VowifiSupported="yes")


def test_end(b):
    on(b)
    expect(b.stop() == 0, "ended with an error")
    expect(not b.traces(), "traces: %s" % b.traces())


def test_crash(b):
    b.start()
    on(b)
    tunnel = Tunnel(b, 0x5000)
    tunnel_up(b, tunnel, 90)
    b.stop(signal.SIGKILL)
    left = b.traces()
    expect(not [x for x in left if x in ("modem_to_wlan", "wlan_to_modem")], "programs stay after a crash")
    sh(b.program + " --clean-up")
    expect(b.traces() in ([], ["ports"]), "traces: %s" % b.traces())
    b.start()
    b.modem.requests.clear()
    b.modem.wait_request(DSD, 0x20, match=online)
    b.stop()
    tunnel.close()


def test_nothing_secret_in_the_log(b):
    b.log.flush()
    with open(b.dir + "/log") as f:
        text = f.read()
    ours = "\n".join(line for line in text.splitlines() if line.startswith("** ") and "NetworkManager" not in line)
    expect("channel 1: tunnel" in ours, "nothing logged at all")
    for word in (PHONE4, PHONE6, EPDG4, EPDG6, b.new.enc_in.hex(), b.new.auth_out.hex(), "ssid"):
        expect(word not in ours, "in the log: " + word)


def main():
    program = os.path.abspath(sys.argv[1])
    b = Bench(program)
    b.set_up()
    for name, test in [(n, f) for n, f in globals().items() if n.startswith("test_")]:
        start = time.monotonic()
        try:
            test(b)
            print("ok    %s (%.1f s)" % (name[5:], time.monotonic() - start), flush=True)
        except Exception as e:
            failed.append(name)
            print("FAIL  %s: %s: %s" % (name[5:], type(e).__name__, e), flush=True)
            if FIRST:
                break
    if b.service:
        b.stop(signal.SIGKILL)
    if failed or VERBOSE:
        b.log.flush()
        print(open(b.dir + "/log").read()[-12000:])
    print("%d failed" % len(failed))
    return 1 if failed else 0


sys.exit(main())
