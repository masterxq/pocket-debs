#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests for a bearer for IMS next to the internet, on both SIMs, with the plugin mtk-eccci and a simulated modem.

usage: ims.py <build directory of ../calls/build.sh> [-v] [-j N] [--keep DIR] [scenario...]

Two SIMs as on the device: each has a command and a URC channel and PDN ids of its own; the interface reports of both come
on one network channel without the SIM, and the net ports belong to the modem object of SIM 1, the data SIM. Internet is
on SIM 1. An activation shows its three parts (reply, "+CGEV", "+EIF") together, or a scenario sends them later and in
any order. IMS is IPv6 with three P-CSCF. All APNs and addresses are invented. Every scenario ends with the
internet bearer unchanged: connected, on the same net port and PDN, unless the scenario itself ended it.

The scenario resume runs only when named: it needs a build with -Dsystemd_suspend_resume=true. A small stand-in for
systemd-logind on the private bus announces suspend and resume; the system bus is never used.
"""

import argparse
import concurrent.futures
import importlib.util
import os
import re
import signal
import sys
import time

from gi.repository import Gio, GLib

sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location("bearers", os.path.join(os.path.dirname(os.path.abspath(__file__)), "run.py"))
run = importlib.util.module_from_spec(spec)
spec.loader.exec_module(run)
calls, Failed, pause, MM = run.calls, run.Failed, run.pause, run.MM
INTERNET, IMS = run.INTERNET, run.IMS
Plain = run.Modem.__bases__[0]   # without the PDNs of run.py
TYPE_DEFAULT, TYPE_MMS, TYPE_IMS = 1 << 1, 1 << 3, 1 << 2     # MMBearerApnType
IPV4, IPV6, IPV4V6 = 1, 2, 4    # MMBearerIpFamily
OPERATOR = ".mnc001.mcc001.gprs"


def dotted(last, prefix=(0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 1)):
    return ".".join(str(x) for x in (*prefix, 0, 0, 0, 0, 0, 0, last >> 8, last & 255))


MASK = "." + ".".join(["255"] * 8 + ["0"] * 8)


class Pdn:
    def __init__(self, slot, cid, apn, kind, ident):
        self.slot, self.cid, self.apn, self.kind, self.id = slot, cid, apn, kind, ident
        self.reported = apn + OPERATOR
        self.host = ident // 100 + 16 * slot    # the last part of the addresses
        self.v4 = "192.0.2.%d" % self.host if kind != "ims" else ""
        self.v6 = dotted(self.host) if kind == "ims" else ""
        self.pcscf = [dotted(0x5000 + i) for i in range(3)] if kind == "ims" else []
        self.bare = False       # no addresses in the reply to AT+CGCONTRDP

    def identifier(self, host, v4=True):
        """An IPv6 address of the given identifier, as on the device: link-local, and only in AT+CGPADDR and "+EIF"."""
        self.host, self.bare = host, True
        self.v6 = dotted(host, (0xfe, 0x80, 0, 0, 0, 0, 0, 0))
        if not v4:
            self.v4 = ""

    def ifup(self):
        ll = "FE:80:0:0:0:0:0:0:0:0:0:0:0:0:%X:%X" % (self.host >> 8, self.host & 255)
        return "+EIF: %d, ifup, %d, %s, 0" % (
            self.id, (self.v4 > "") + 2 * (self.v6 > ""), ", ".join(a for a in (self.v4, self.v6 and ll) if a))

    def details(self):
        """AT+CGCONTRDP: two P-CSCF in a line."""
        lines = []
        for i in range(0, max(len(self.pcscf), 1), 2):
            p = (self.pcscf[i:i + 2] + ["", ""])[:2]
            lines.append('+CGCONTRDP: %d,5,"%s","%s","","%s","","%s","%s",%d' % (
                self.cid, self.reported, "" if self.bare else self.v4 or self.v6 + MASK, "192.0.2.53" if self.v4 else "", *p, self.kind == "ims"))
        return "\r\n".join(lines)


class Network(Plain):
    """The two channels both SIMs share, and the interfaces: one pool, never the one given last."""

    def __init__(self, tag, log):
        super().__init__(tag + "-nw", lambda text: log("nw" + text))
        self.count, self.last, self.used = 0, None, {}  # ccmni -> id, until the host confirms "down"
        self.later = None       # a list: the reports are kept back here

    def interface(self):
        n = next(i for i in range(8) if i not in self.used and i != self.last)
        self.count, self.last = self.count + 1, n
        self.used[n] = 100 * self.count + n
        return self.used[n]

    def report(self, *lines):
        if self.later is not None:
            self.later.append(lines)
        elif "1" in self.conns:
            self.send("1", "".join("\r\n%s\r\n" % x for x in lines))

    def flush(self, order=1):
        later, self.later = self.later, None
        for lines in later[::order]:
            self.report(*lines)
            pause(0.05)

    def run(self, cmd):
        m = re.match(r'\+EIF=(\d+),"ifst","down"', cmd)
        if m:
            self.used = {n: i for n, i in self.used.items() if i != int(m.group(1))}
        return None


class Slot(Plain):
    def __init__(self, tag, number, network, log):
        super().__init__("%s-slot%d" % (tag, number), lambda text: log("%d:%s" % (number, text)))
        self.number, self.network = number, network
        self.primary = "1"
        self.pdns, self.table, self.allowed = {}, {}, False
        self.foreign = set()        # ids the AT side does not use
        self.change = None          # called with each new PDN before it is reported
        self.cgev = "reply"         # where "+CGEV: ME PDN ACT" comes: reply, urc, or a list that keeps it back
        self.reject = {}            # APN type -> error
        self.dedicated = {}         # dedicated bearers: id -> (id of the PDN, EPS bearer identity)
        self.details = None         # replaces the reply to AT+CGCONTRDP: function(id)
        self.release_error = None
        self.cireg = "0,0"
        self.mnc = 2                # digits
        self.switch, self.switch_delay = False, 0   # AT+EIMSCFG: off after each start of the modem
        self.operators = ""         # AT+ECFGSET="mncmcc_whitelist", kept for good

    def pdn(self, apn):
        return next((p for p in self.pdns.values() if p.apn == apn), None)

    def apns(self):
        return sorted(p.apn for p in self.pdns.values())

    def activate(self, apn, kind):
        cid = next(i for i in range(1, 8) if i not in self.pdns)
        p = self.pdns[cid] = Pdn(self.number, cid, apn, kind, self.network.interface())
        if self.change:
            self.change(p)
        self.network.report(p.ifup(), "+EIF: %d, mtu, 1400" % p.id)
        event = "+CGEV: ME PDN ACT %d" % cid
        if self.cgev == "reply":
            return event
        if isinstance(self.cgev, list):
            self.cgev.append(event)
        else:
            self.urc(event)
        return None

    def gone(self, apn, cgev=True, eif=True):
        """The network takes the PDN away; the reports can get lost."""
        p = self.pdn(apn)
        del self.pdns[p.cid]
        if cgev:
            self.urc("+CGEV: NW PDN DEACT %d" % p.cid)
        if eif:
            self.network.report("+EIF: %d, ifdown, 0" % p.id)
        return p

    def command(self, ch, line):
        cmd, error = line[2:], None
        if re.match(r'\+EPDN=\d+,"ifst"', cmd):    # no reply before the interface is confirmed as up
            self.commands.append(line)
            return
        m = re.match(r'\+EAPNACT=1,"([^"]*)","([^"]*)"', cmd)
        if m:
            p = self.pdn(m.group(1))
            if m.group(2) in self.reject:
                error = self.reject[m.group(2)]
            elif m.group(2) == "ims" and not self.switch:
                error = 5873
            elif p and p.cid not in self.foreign:
                error = 5847
            elif m.group(2) != "ims" and not self.allowed:
                error = 5745
            elif m.group(1) not in self.table or "type=" + m.group(2) not in self.table[m.group(1)]:
                error = 5746
        m = re.match(r"\+EAPNACT=0,(\d+),1", cmd)
        if m:
            error = self.release_error or (5842 if int(m.group(1)) not in self.pdns else None)
        m = re.match(r"\+(?:CGCONTRDP|CGPADDR)=(\d+)", cmd)
        if m and int(m.group(1)) not in self.pdns:
            error = 0
        if cmd == "+EDALLOW=1" and self.number != 1:
            error = 4117
        fail = dict(self.fail)
        if error is not None:
            self.fail[cmd] = "+CME ERROR: %d" % error
        super().command(ch, line)
        self.fail = fail

    def run(self, cmd):
        if cmd == "+EAPNSET":
            self.table = {}
        m = re.match(r'\+EAPNSET="([^"]*)",2,"([^"]*)"', cmd)
        if m:
            self.table[m.group(1)] = m.group(2)
        if re.match(r"\+EIMSCFG=1,0,[01],0,0,1$", cmd):
            def on():
                self.switch = True
            GLib.timeout_add(self.switch_delay, on) if self.switch_delay else on()
        if cmd == '+ECFGGET="mncmcc_whitelist"':
            return '+ECFGGET:"mncmcc_whitelist","%s"' % self.operators
        m = re.fullmatch(r'\+ECFGSET="mncmcc_whitelist","(\d*)"', cmd)
        if m:
            self.operators = m.group(1)
        if cmd in ("+EDALLOW=0", "+EDALLOW=1"):
            self.allowed = cmd[-1] == "1"
        m = re.match(r'\+EAPNACT=1,"([^"]*)","([^"]*)"', cmd)
        if m:
            p = self.pdn(m.group(1))
            if p:               # set up by someone else: shared, without a new report
                self.foreign.discard(p.cid)
                return "+CGEV: ME PDN ACT %d" % p.cid
            return self.activate(*m.groups())
        m = re.match(r"\+EAPNACT=0,(\d+),1", cmd)
        if m:
            p = self.pdns.pop(int(m.group(1)))
            self.network.report("+EIF: %d, ifdown, 0" % p.id)
            return "+CGEV: ME PDN DEACT %d" % p.cid
        m = re.match(r"\+CGACT=0,(\d+)", cmd)
        if m and int(m.group(1)) in self.pdns:
            self.network.report("+EIF: %d, ifdown, 0" % self.pdns.pop(int(m.group(1))).id)
        if re.match(r"\+CFUN=[04]", cmd):
            for p in list(self.pdns.values()):
                self.gone(p.apn, cgev=False)
        if cmd == "+CRSM=176,12258,0,0,10":
            return '+CRSM: 144,0,"9810010000000000000%d"' % self.number
        if cmd == "+CRSM=176,28589,0,0,4":
            return '+CRSM: 144,0,"0000000%d"' % self.mnc
        if cmd == "+CGDCONT=?":
            return "\r\n".join('+CGDCONT: (0-15),"%s",,,(0),(0)' % t for t in ("IP", "IPV6", "IPV4V6"))
        if cmd == "+CGACT?":
            return "\r\n".join("+CGACT: %d,%d" % (i, i in self.pdns) for i in range(1, 11))
        if cmd == "+CIREG?":
            return "+CIREG: " + self.cireg
        m = re.match(r'\+(?:EPDN|CGPADDR)=(\d+)', cmd)
        if m:
            p = self.pdns[int(m.group(1))]
            if cmd.startswith("+CGPADDR"):
                return "+CGPADDR: %d," % p.cid + ",".join('"%s"' % a for a in (p.v4, p.v6) if a)
            return cmd.endswith('"addr"') and '+EPDN: %d,"addr",%d,"%s"' % (p.cid, 1 if p.v4 else 2, p.v4 or p.v6) or None
        m = re.fullmatch(r"\+CGSCONTRDP(?:=(\d+))?", cmd)
        if m:
            return "\r\n".join("+CGSCONTRDP: %d,%d,%d,0" % (c, *d) for c, d in self.dedicated.items() if m.group(1) in (None, str(c)))
        m = re.match(r"\+CGCONTRDP=(\d+)", cmd)
        if m:
            p = self.pdns[int(m.group(1))]
            return self.details(p) if self.details else p.details()
        return super().run(cmd)


class Bench(run.Bench):
    options = []

    def __init__(self, build, name, verbose, keep):
        super().__init__(build, name, verbose, keep)
        self.modem.service.stop()
        self.modem.service.close()
        tag = "%d-%s" % (os.getpid(), name)
        self.network = Network(tag, self.log)
        self.slots = {n: Slot(tag, n, self.network, self.log) for n in (1, 2)}
        self.modems = {}
        self.kept = None
        self.use(1)

    def use(self, slot):
        self.modem, self.slot = self.slots[slot], slot
        self.path = self.modems.get(slot)
        return self.modem

    def close(self):
        for m in (self.network, self.slots[1], self.slots[2]):
            if m is not self.modem:
                m.service.stop()
                m.service.close()
        super().close()

    def objects(self):
        for path in self.dbus(run.MM_PATH, "org.freedesktop.DBus.ObjectManager", "GetManagedObjects")[0]:
            self.modems[int(self.prop(path, MM + ".Modem", "Device")[-1])] = path
        return len(self.modems) == 2

    def start_manager(self):
        self.modems = {}
        self.procs.append(calls.subprocess.Popen(
            [self.build + "/src/ModemManager", "--test-session", "--no-auto-scan", "--test-enable", "--debug",
             "--test-plugin-dir=" + self.build + "/src/plugins", *self.options],
            env={**os.environ, "DBUS_SESSION_BUS_ADDRESS": self.address,
                 "DBUS_SYSTEM_BUS_ADDRESS": self.address}, stdout=self.mmlog, stderr=self.mmlog))
        self.wait(self.owned, "ModemManager on the bus")
        for n, s in self.slots.items():
            names = s.names + (self.network.names + ["ccmni%d" % i for i in range(8)] if n == 1 else [])
            self.request(run.MM_PATH, MM + ".Test", "SetProfile",
                         GLib.Variant("(ssas)", ("mtk-eccci-sim%d" % n, "mtk-eccci", names)))
        self.wait(self.objects, "modem objects", 60)
        for n in self.slots:
            self.use(n)
            self.wait(lambda: self.prop(self.path, MM + ".Modem", "State") == 3, "modem initialized", 60)
            self.request(self.path, MM + ".Modem", "Enable", GLib.Variant("(b)", (True,)))
        for n in self.slots:
            self.use(n)
            self.wait(lambda: self.prop(self.path, MM + ".Modem", "State") >= 6, "modem enabled", 90)
            self.wait(lambda: "AT+CLCC" in self.modem.commands, "first call list", 20)
        pause(0.3)
        for s in (self.network, *self.slots.values()):
            s.commands.clear()
        self.use(1)

    def bearer(self, slot, apn=IMS, apn_type=TYPE_IMS, ip_type=IPV6):
        self.use(slot)
        settings = {"apn": GLib.Variant("s", apn), "ip-type": GLib.Variant("u", ip_type)}
        if apn_type:
            settings["apn-type"] = GLib.Variant("u", apn_type)
        return self.dbus(self.path, MM + ".Modem", "CreateBearer", GLib.Variant("(a{sv})", (settings,)))[0]

    def bring_up(self, path):
        return self.request(path, MM + ".Bearer", "Connect")

    def take_down(self, path):
        return self.request(path, MM + ".Bearer", "Disconnect")

    def get(self, path, name):
        return self.prop(path, MM + ".Bearer", name)

    def on(self, path):
        return self.get(path, "Connected")

    def internet(self):
        self.use(1)
        self.net = self.bearer(1, INTERNET, None, IPV4)
        self.done(self.bring_up(self.net))
        self.keep_internet()
        return self.net

    def keep_internet(self):
        """What must not change from here on."""
        self.kept = self.state_of_internet()
        if not self.kept[0]:
            raise Failed("internet is not connected")

    def state_of_internet(self):
        p = self.slots[1].pdn(INTERNET)
        return self.on(self.net), self.get(self.net, "Interface"), self.get(self.net, "Ip4Config"), p and (p.cid, p.id)

    def check(self, slot, path, cid=None):
        """The bearer has the PDN for IMS of that SIM, and what the modem says about it."""
        p = self.slots[slot].pdn(IMS)
        if not p or not self.on(path) or (cid and p.cid != cid):
            raise Failed("no IMS bearer on SIM %d" % slot)
        c = self.get(path, "Ip6Config")
        got = self.get(path, "Interface"), self.get(path, "ProfileId"), c.get("address"), c.get("mtu")
        want = "ccmni%d" % (p.id % 100), p.cid, "fe80::%x" % p.host, 1400
        if got != want:
            raise Failed("bearer %s, PDN %s" % (got, want))
        if any(k.startswith("dns") for k in c) or self.get(path, "Ip4Config").get("method"):
            raise Failed("more than IPv6 without DNS: %s" % c)
        if 'AT+EIF=%d,"ifst","up",2' % p.id not in self.network.commands:
            raise Failed("interface not confirmed: %s" % self.network.commands)
        return p, [c[k] for k in sorted(c) if k.startswith("pcscf")]

    def sent(self, slot, pattern):
        return [c for c in self.slots[slot].commands if re.match(pattern, c)]

    def none_sent(self, slot, pattern):
        if self.sent(slot, pattern):
            raise Failed("sent on SIM %d: %s" % (slot, self.sent(slot, pattern)))

    def downs(self):
        return [int(c[7:].split(",")[0]) for c in self.network.commands if '"down"' in c]

    def end(self):
        pause(0.5)
        if self.procs[1].poll() is not None:
            raise Failed("ModemManager ended")
        if self.kept and self.state_of_internet() != self.kept:
            raise Failed("internet was %s, is %s" % (self.kept, self.state_of_internet()))


SWITCH = "AT+EIMSCFG=1,0,0,0,0,1"
PCSCF = ["2001:db8:0:1::500%d" % i for i in range(3)]


def basic(b, slot):
    b.internet()
    before = b.get(b.net, "Interface")
    b.slots[1].commands.clear()
    ims = b.bearer(slot)
    b.done(b.bring_up(ims))
    p, pcscf = b.check(slot, ims)
    if pcscf != PCSCF:
        raise Failed("P-CSCF: %s" % pcscf)
    if b.get(ims, "Interface") == before:
        raise Failed("both on " + before)
    if b.sent(slot, r"AT\+EAPNACT=1") != ['AT+EAPNACT=1,"ims","ims",0,,"dnn=ims",,0']:
        raise Failed("activation: %s" % b.sent(slot, r"AT\+EAPNACT"))
    b.none_sent(slot, r"AT\+(EDALLOW|CGDCONT|CGACT=|CGATT|CFUN)")
    table = b.slots[slot].table
    if "type=ims" not in table[IMS] or (slot == 1) != (INTERNET in table and "type=default" in table[INTERNET]):
        raise Failed("APN table: %s" % table)
    b.end()
    b.done(b.take_down(ims))
    if b.sent(slot, r"AT\+(EAPNACT=0|CGACT=0)") != ["AT+EAPNACT=0,%d,1" % p.cid] or b.slots[slot].pdn(IMS):
        raise Failed("release: %s" % b.sent(slot, r"AT\+(EAPNACT|CGACT)"))
    pause(0.3)
    if b.downs() != [p.id]:
        raise Failed("interfaces confirmed as down: %s" % b.downs())
    # and again, on the net port that is free now
    b.done(b.bring_up(ims))
    b.check(slot, ims)
    b.done(b.take_down(ims))


def ims_data_sim(b):
    basic(b, 1)


def ims_other_sim(b):
    basic(b, 2)
    b.none_sent(1, r"AT\+(EAPN|EPDN|EIF|CGACT|CGCONTRDP|EDALLOW)")


def ims_switch(b):
    """Voice over LTE is switched on before each activation, on the SIM of the bearer and never for the internet."""
    b.internet()
    b.none_sent(1, r"AT\+EIMS")
    for slot in 2, 1:
        ims = b.bearer(slot)
        for i in 1, 2:
            b.slots[slot].switch = False    # the modem was started again
            b.done(b.bring_up(ims))
            b.check(slot, ims)
            b.done(b.take_down(ims))
            order = b.sent(slot, r"AT\+(EIMSCFG|EAPNACT=1)")
            if order[-2:] != [SWITCH, 'AT+EAPNACT=1,"ims","ims",0,,"dnn=ims",,0'] or len(b.sent(slot, r"AT\+EIMS")) != i:
                raise Failed("sent on SIM %d: %s" % (slot, order))
        if slot == 2:
            b.none_sent(1, r"AT\+EIMS")


OPERATORS = {2: "112013001", 3: "1130103001"}


def ims_operators(b):
    """The operator of the card is put into the setting of its slot before IMS is switched on, only if it is not there,
    and it is looked at once."""
    b.internet()
    b.none_sent(1, r"AT\+ECFG")
    ims, m = b.bearer(2), b.slots[2]

    def up(*want):
        m.commands.clear()
        b.done(b.bring_up(ims))
        b.check(2, ims)
        b.done(b.take_down(ims))
        got = [re.sub('"mncmcc_whitelist",?', "", x) for x in b.sent(2, r"AT\+(ECFG|EIMSCFG)")]
        if got != [*want, SWITCH]:
            raise Failed("sent: %s" % got)
    get, set_ = "AT+ECFGGET=", 'AT+ECFGSET="%s"' % OPERATORS[2]
    m.operators = "112233262"       # another card was in the slot
    m.fail['+ECFGSET="mncmcc_whitelist","%s"' % OPERATORS[2]] = "+CME ERROR: 100"
    up(get, set_)                   # the bearer comes up all the same
    m.fail = {'+ECFGGET="mncmcc_whitelist"': "+CME ERROR: 100"}
    up(get, set_)
    if m.operators != OPERATORS[2]:
        raise Failed("setting: %s" % m.operators)
    up()
    b.none_sent(1, r"AT\+ECFG")


def ims_operators_set_already(b):
    b.internet()
    b.slots[2].operators = OPERATORS[2]
    b.done(b.bring_up(b.bearer(2)))
    if len(b.sent(2, r"AT\+ECFGGET")) != 1:
        raise Failed("not looked at")
    b.none_sent(2, r"AT\+ECFGSET")


def ims_operators_three_digits(b):
    b.internet()
    ims = b.bearer(2)
    b.done(b.bring_up(ims))
    if b.slots[2].operators != OPERATORS[3]:
        raise Failed("setting: %s" % b.slots[2].operators)


def ims_switch_takes_time(b):
    b.internet()
    b.slots[2].switch_delay = 1200
    ims = b.bearer(2)
    b.done(b.bring_up(ims))
    b.check(2, ims)
    if len(b.sent(2, r"AT\+EIMS")) != 1:
        raise Failed("sent: %s" % b.sent(2, r"AT\+EIMS"))


def ims_without_voice_support(b):
    """The network has no voice over IMS: refused for good, in reasonable time."""
    b.internet()
    b.slots[2].reject = {"ims": 5873}
    ims = b.bearer(2)
    start = time.monotonic()
    r = b.bring_up(ims)
    b.wait(lambda: r, "answer", 12)
    if r[0] == "ok" or time.monotonic() - start > 8 or b.on(ims):
        raise Failed("%s after %.1f s" % (r, time.monotonic() - start))


def ims_both_sims(b):
    """The PDN ids are the same on both SIMs: the end of one says nothing about the other."""
    b.internet()
    one, two = b.bearer(1), b.bearer(2)
    b.done(b.bring_up(one))
    b.done(b.bring_up(two))
    b.done(b.take_down(two))
    b.done(b.bring_up(two))
    p1, p2 = b.check(1, one)[0], b.check(2, two)[0]
    if b.slots[1].pdn(INTERNET).cid != p2.cid:
        raise Failed("the test needs the same PDN id on both SIMs")
    b.slots[2].gone(IMS)
    b.wait(lambda: not b.on(two), "end of the bearer on SIM 2")
    pause(0.3)
    b.check(1, one)
    if p2.id not in b.downs() or p1.id in b.downs():
        raise Failed("confirmed as down: %s" % b.downs())


def ims_only_interface_report(b):
    """The end of the PDN on SIM 2 is only reported on the network channel, which is at the modem object of SIM 1."""
    b.internet()
    two = b.bearer(2)
    b.done(b.bring_up(two))
    b.slots[2].gone(IMS, cgev=False)
    b.wait(lambda: not b.on(two), "end of the bearer on SIM 2")


def ims_missing_pcscf(b):
    b.internet()
    b.slots[2].change = lambda p: setattr(p, "pcscf", [])
    ims = b.bearer(2)
    b.done(b.bring_up(ims))
    if b.check(2, ims)[1]:
        raise Failed("P-CSCF out of nowhere")


def ims_missing_address(b):
    b.internet()
    b.slots[2].details = lambda p: '+CGCONTRDP: %d,5,"%s"' % (p.cid, p.reported)
    ims = b.bearer(2)
    b.done(b.bring_up(ims))
    b.check(2, ims)


def ims_missing_apn(b):
    """Whose PDN it is cannot be told: neither used nor released. The next attempt does."""
    b.internet()
    m = b.slots[1]
    m.details = lambda p: '+CGCONTRDP: %d,5' % p.cid
    m.commands.clear()
    ims = b.bearer(1)
    b.done(b.bring_up(ims), error="whose PDN")
    b.none_sent(1, r"AT\+EAPNACT=0")
    old = m.pdn(IMS)
    m.details = None
    b.done(b.bring_up(ims), 20)
    if b.sent(1, r"AT\+EAPNACT=0") != ["AT+EAPNACT=0,%d,1" % old.cid]:
        raise Failed("released: %s" % b.sent(1, r"AT\+EAPNACT=0"))
    b.check(1, ims)


def ims_details_refused(b):
    b.internet()
    b.slots[2].fail["+CGCONTRDP=1"] = "+CME ERROR: 100"
    ims = b.bearer(2)
    b.done(b.bring_up(ims), error="whose PDN")
    b.none_sent(2, r"AT\+EAPNACT=0")
    b.slots[2].fail.clear()
    b.done(b.bring_up(ims), 20)
    b.check(2, ims)


def ims_interface_of_the_other_sim(b):
    """Only the report of a PDN of the other SIM is there: not taken, and not touched."""
    b.internet()
    other = Pdn(1, 5, "other.invalid", "ims", b.network.interface())
    b.network.report(other.ifup(), "+EIF: %d, mtu, 1500" % other.id)
    b.network.later = []
    ims = b.bearer(2)
    b.done(b.bring_up(ims), 15, error="no matching ccmni")
    if other.id in b.downs() or b.slots[2].pdn(IMS):
        raise Failed("down: %s, PDNs %s" % (b.downs(), b.slots[2].apns()))
    b.network.later = None
    b.done(b.bring_up(ims))
    b.check(2, ims)


def ims_wrong_apn_type(b):
    """The internet stays with the data SIM, and a bearer for IMS is for nothing else."""
    b.internet()
    for slot, apn_type in ((2, None), (2, TYPE_DEFAULT), (1, TYPE_IMS | TYPE_DEFAULT), (2, TYPE_IMS | TYPE_MMS)):
        try:
            b.bearer(slot, apn_type=apn_type)
        except GLib.Error as e:
            if "not the data SIM" in e.message or "other APN types" in e.message:
                continue
            raise
        raise Failed("bearer of type %s on SIM %d" % (apn_type, slot))
    b.none_sent(2, r"AT\+(EAPN|EDALLOW)")


def ims_same_apn(b):
    """The PDN would be shared, and its end would be the end for both."""
    b.internet()
    ims = b.bearer(1, INTERNET)
    b.done(b.bring_up(ims), error="in use by another")
    first, second = b.bearer(1), b.bearer(1)
    b.done(b.bring_up(first))
    b.done(b.bring_up(second), error="in use by another")
    plain = b.bearer(1, IMS, None, IPV4)
    b.done(b.bring_up(plain), error="in use by another")
    b.check(1, first)
    b.none_sent(1, r"AT\+EAPNACT=0")


def ims_id_used_again(b):
    """Internet gets the id IMS had, then a report about that id comes late."""
    ims = b.bearer(1)
    b.done(b.bring_up(ims))
    p = b.check(1, ims, 1)[0]
    b.done(b.take_down(ims))
    b.internet()
    if b.slots[1].pdn(INTERNET).cid != p.cid:
        raise Failed("the test needs the same id")
    b.slots[1].urc("+CGEV: NW PDN DEACT %d" % p.cid)
    pause(0.5)
    b.end()
    # a real one is believed
    b.kept = None
    b.slots[1].gone(INTERNET, eif=False)
    b.wait(lambda: not b.on(b.net), "end of the internet bearer")


def ims_id_used_again_unseen(b):
    """The end of the PDN for IMS got lost, internet has its id: the bearer for IMS must not take it down."""
    ims = b.bearer(1)
    b.done(b.bring_up(ims))
    p = b.slots[1].gone(IMS, cgev=False, eif=False)
    b.internet()
    if b.slots[1].pdn(INTERNET).cid != p.cid:
        raise Failed("the test needs the same id")
    b.wait(lambda: not b.on(ims), "end of the bearer for IMS")
    b.done(b.take_down(ims))
    b.none_sent(1, r"AT\+(EAPNACT|CGACT)=0")


def ims_id_reported_of_another(b):
    """While the bearer for IMS is set up only the id of the internet PDN is reported as activated."""
    b.internet()
    m = b.slots[1]
    m.cgev = []
    m.change = lambda p: m.urc("+CGEV: ME PDN ACT %d" % m.pdn(INTERNET).cid)
    ims = b.bearer(1)
    b.done(b.bring_up(ims))
    b.check(1, ims)
    b.end()
    b.done(b.take_down(ims))


def ims_id_taken_over(b):
    """The end of the PDN for IMS is reported when another PDN already has its id: the bearer ends all the same."""
    b.internet()
    ims = b.bearer(2)
    b.done(b.bring_up(ims))
    p = b.slots[2].gone(IMS, cgev=False, eif=False)
    b.slots[2].pdns[p.cid] = Pdn(2, p.cid, "other", "default", b.network.interface())
    b.slots[2].urc("+CGEV: NW PDN DEACT %d" % p.cid)
    b.wait(lambda: not b.on(ims), "end of the bearer for IMS")
    b.none_sent(2, r"AT\+(EAPNACT|CGACT)=0")


def ims_interface_in_use(b):
    """The modem names the interface of the internet bearer: no second bearer on it."""
    b.internet()
    used = b.slots[1].pdn(INTERNET).id
    b.slots[2].change = lambda p: setattr(p, "id", used + 100)
    ims = b.bearer(2)
    b.done(b.bring_up(ims), 15, "no matching ccmni net port")
    pause(0.3)
    if b.on(ims) or used in b.downs():
        raise Failed("confirmed as down: %s" % b.downs())


def ims_late_ifdown(b):
    """The interface of the PDN before goes down when the next one is up."""
    b.internet()
    ims = b.bearer(2)
    b.done(b.bring_up(ims))
    old = b.check(2, ims)[0]
    b.network.later = []
    b.done(b.take_down(ims))
    late, b.network.later = b.network.later, None
    b.done(b.bring_up(ims))
    b.check(2, ims)
    for lines in late:
        b.network.report(*lines)
    pause(0.5)
    b.check(2, ims)
    if b.downs().count(old.id) != 1:
        raise Failed("confirmed as down: %s, not once %d" % (b.downs(), old.id))


def ims_ifdown_while_connecting(b):
    b.internet()
    m = b.slots[2]
    b.network.hold.add("+EIF=")
    ims = b.bearer(2)
    r = b.bring_up(ims)
    b.wait(lambda: b.network.held, "interface confirmed")
    m.gone(IMS)
    pause(0.2)
    b.network.release()
    b.done(r, error="went down again")
    if b.on(ims):
        raise Failed("connected")
    b.none_sent(2, r"AT\+EAPNACT=0")
    b.done(b.bring_up(ims))
    b.check(2, ims)


def overlap(b, first, order):
    """Internet on SIM 1 and IMS on SIM 2 at the same time: replies and interface reports in the given order."""
    warm = b.bearer(1)      # the first one of all: from then on PDNs are told apart
    b.done(b.bring_up(warm))
    b.done(b.take_down(warm))
    b.network.later = []
    for s in b.slots.values():
        s.hold.add("+EAPNACT=1")
    b.net, ims = b.bearer(1, INTERNET, None, IPV4), b.bearer(2)
    requests = {}
    for slot, path in ((1, b.net), (2, ims)):
        requests[slot] = b.bring_up(path)
        b.wait(lambda: b.slots[slot].held, "activation")
    if first == "report":
        b.network.flush(order)
    for slot in (1, 2)[::order]:
        b.slots[slot].release()
        pause(0.1)
    if first == "reply":
        pause(0.3)
        b.network.flush(order)
    b.done(requests[1])
    b.done(requests[2])
    b.keep_internet()
    if b.kept[1] != "ccmni%d" % (b.slots[1].pdn(INTERNET).id % 100):
        raise Failed("internet is on " + b.kept[1])
    b.check(2, ims)


def ims_overlap_replies_first(b):
    overlap(b, "reply", 1)


def ims_overlap_replies_first_reversed(b):
    overlap(b, "reply", -1)


def ims_overlap_reports_first(b):
    overlap(b, "report", 1)


def ims_overlap_reports_first_reversed(b):
    overlap(b, "report", -1)


def ims_overlap_from_the_start(b):
    """The internet bearer waits for its reply when the first bearer for IMS of all comes, on the same or the other SIM."""
    for slot in (2, 1):
        b.network.later = []
        b.slots[1].hold.add('+EAPNACT=1,"%s"' % INTERNET)
        b.net, ims = b.bearer(1, INTERNET, None, IPV4), b.bearer(slot)
        r = b.bring_up(b.net)
        b.wait(lambda: b.slots[1].held, "activation")
        i = b.bring_up(ims)
        pause(0.5)
        b.slots[1].release()
        pause(0.3)
        b.network.flush(-1)
        b.done(r)
        b.done(i)
        b.keep_internet()
        b.check(slot, ims)
        b.done(b.take_down(ims))
        b.end()
        b.done(b.take_down(b.net))
        b.kept = None


def ims_overlap_same_sim(b):
    """The ids of both PDNs of one SIM are reported late and in the wrong order."""
    m = b.slots[1]
    m.cgev, b.network.later = [], []
    ims = b.bearer(1)
    b.net = b.bearer(1, INTERNET, None, IPV4)
    i, r = b.bring_up(ims), b.bring_up(b.net)
    b.wait(lambda: len(m.pdns) == 2, "both PDNs")
    m.urc(*m.cgev[::-1])
    b.network.flush(-1)
    b.done(i)
    b.done(r)
    b.keep_internet()
    b.check(1, ims)
    if b.kept[1] != "ccmni%d" % (m.pdn(INTERNET).id % 100):
        raise Failed("internet is on " + b.kept[1])


def same_identifier(b, v4, first, when):
    """Internet and IMS of one SIM at the same time, the network gives both the same IPv6 interface identifier.

    v4: the internet has an IPv4 address besides; first: the bearer that starts; when: the interface reports come during
    the activation, or late in the given order; "busy": during it, but read together with the reply. Returns the bearer for IMS, its request and the time both had their reports.
    """
    m = b.slots[1]
    m.change = lambda p: p.identifier(0x4711, v4)
    b.net, ims = b.bearer(1, INTERNET, None, IPV4V6 if v4 else IPV6), b.bearer(1)
    for path in b.net, ims:         # the APN table is there
        b.done(b.bring_up(path))
        b.done(b.take_down(path))
    pause(0.3)
    b.network.commands.clear()
    m.commands.clear()
    b.network.later = None if when == "during" else []
    # as on the device: the second AT+EAPNACT=1 is in the queue before the first PDN is looked at
    m.hold.add("+EIMSCFG" if first == IMS else "+EDALLOW=1")
    requests = {}
    for path in (ims, b.net) if first == IMS else (b.net, ims):
        requests[path] = b.bring_up(path)
        b.wait(lambda: m.held, "first step")
    pause(0.2)
    m.release()
    if when == "busy":
        m.hold.add("+EAPNACT=1")
        b.wait(lambda: m.held, "activation")
        pause(0.2)
        b.procs[-1].send_signal(signal.SIGSTOP)
        b.network.flush()
        m.release()
        pause(0.1)
        b.procs[-1].send_signal(signal.SIGCONT)
    b.wait(lambda: len(m.pdns) == 2, "both PDNs")
    order = [c for c in m.commands if re.match(r"AT\+(EAPNACT|CGCONTRDP)", c)][:2]
    if [c[12:].split('"')[1:2] for c in order] != ([[IMS], [INTERNET]] if first == IMS else [[INTERNET], [IMS]]):
        raise Failed("not one right after the other: %s" % m.commands)
    if when not in ("during", "busy"):
        pause(0.3)
        b.network.flush(when)
    since = time.monotonic()
    b.done(requests[b.net])
    if b.get(b.net, "Interface") != "ccmni%d" % (m.pdn(INTERNET).id % 100):
        raise Failed("internet is on " + b.get(b.net, "Interface"))
    if 'AT+EIF=%d,"ifst","up",%d' % (m.pdn(INTERNET).id, 3 if v4 else 2) not in b.network.commands:
        raise Failed("interface not confirmed: %s" % b.network.commands)
    b.none_sent(1, r'AT\+EPDN=\d+,"ifst"')
    b.keep_internet()
    return ims, requests[ims], since


def both(b, *how):
    ims, request, since = same_identifier(b, *how)
    b.done(request)
    if time.monotonic() - since > 0.8:
        raise Failed("both after %.1f s" % (time.monotonic() - since))
    b.check(1, ims)
    if len(b.sent(1, r"AT\+EAPNACT")) != 2:
        raise Failed("sent: %s" % b.sent(1, r"AT\+EAPNACT"))
    # and again with the internet up
    b.done(b.take_down(ims))
    b.done(b.bring_up(ims))
    b.check(1, ims)


def ims_same_identifier_ims_first(b):
    both(b, True, IMS, "during")


def ims_same_identifier_internet_first(b):
    both(b, True, INTERNET, "during")


def ims_same_identifier_late(b):
    both(b, True, IMS, 1)


def ims_same_identifier_late_reversed(b):
    both(b, True, IMS, -1)


def ims_same_identifier_late_internet_first(b):
    both(b, True, INTERNET, 1)


def ims_same_identifier_late_internet_first_reversed(b):
    both(b, True, INTERNET, -1)


def ims_same_address_ims_first(b):
    """Nothing but the time of the report tells two PDNs with one and the same IPv6 address from each other."""
    both(b, False, IMS, "during")


def ims_same_address_internet_first(b):
    both(b, False, INTERNET, "during")


def ims_same_address_busy(b):
    """The report and the reply to the activation are on two channels; ModemManager finds both at once."""
    both(b, False, IMS, "busy")


def ims_same_address_busy_internet_first(b):
    both(b, False, INTERNET, "busy")


def gives_way(b, *how):
    """Late, not even that: the internet gets its interface, without the one of IMS in between; IMS tries again later."""
    ims, request, since = same_identifier(b, *how)
    b.done(request, error="gives way")
    if time.monotonic() - since > 1.5:
        raise Failed("after %.1f s" % (time.monotonic() - since))
    pause(0.3)
    if b.slots[1].pdn(IMS):
        raise Failed("the PDN for IMS is still there")
    b.end()
    b.done(b.bring_up(ims))
    b.check(1, ims)


def ims_same_address_late(b):
    gives_way(b, False, IMS, 1)


def ims_same_address_late_reversed(b):
    gives_way(b, False, IMS, -1)


def ims_same_address_late_internet_first(b):
    gives_way(b, False, INTERNET, 1)


def ims_same_address_late_internet_first_reversed(b):
    gives_way(b, False, INTERNET, -1)


def ims_same_address_late_one_missing(b):
    """Only the report of IMS, the first of the two, is there, and late: the internet does not take it for its own."""
    m = b.slots[1]
    report = b.network.report

    def only_ims(*lines):
        if b.network.later is not None and "ifup, 2" in lines[0] and len(b.network.later) == 1:
            kept.append(lines)
        else:
            report(*lines)
    kept = []
    b.network.report = only_ims

    def flush(order):
        lines, b.network.later = b.network.later[0], None
        report(*lines)
        GLib.timeout_add(600, lambda: report(*kept[0]))
    b.network.flush = flush
    gives_way(b, False, IMS, 1)


def ims_same_address_late_slow_release(b):
    """The interface of IMS, which gives way, is the only one reported until its PDN is released: not for the internet."""
    m = b.slots[1]
    report = b.network.report

    def flush(order):
        first, second = b.network.later
        b.network.later = None
        m.hold.add("+EAPNACT=0")
        downs = []
        b.network.report = lambda *lines: downs.append(lines)
        report(*first)

        def released():
            b.network.report = report
            for lines in downs:
                report(*lines)
            m.release()
            report(*second)
        GLib.timeout_add(900, released)
    b.network.flush = flush
    gives_way(b, False, IMS, 1)


def ims_no_report(b):
    """Without any report there is nothing to go by. The command channel stays free, and the PDN is released."""
    m = b.slots[1]
    b.internet()
    b.network.later = []
    ims = b.bearer(1)
    b.done(b.bring_up(ims), 5, error="no matching ccmni")
    b.none_sent(1, r'AT\+EPDN=\d+,"ifst"')
    b.wait(lambda: not m.pdn(IMS), "release")
    b.network.flush()
    b.done(b.bring_up(ims))
    b.check(1, ims)


def ims_same_identifier_left_over(b):
    """A report nobody has taken, of a PDN that is up, does not stop IMS, each time again."""
    b.slots[1].change = lambda p: p.identifier(0x4711)
    b.internet()
    b.network.report("+EIF: 1405, ifup, 3, 192.0.2.77, FE:80:0:0:0:0:0:0:0:0:0:0:0:0:47:11, 0")
    ims = b.bearer(1)
    for _ in range(3):
        since = time.monotonic()
        b.done(b.bring_up(ims))
        if time.monotonic() - since > 0.8:
            raise Failed("after %.1f s" % (time.monotonic() - since))
        b.check(1, ims)
        b.done(b.take_down(ims))


def ims_table_overlap(b):
    """Two bearers of a SIM need the APN table at the same time: one after the other, and it has both at the end."""
    m = b.slots[1]
    m.hold.add("+EAPNLOCK=1")
    ims, b.net = b.bearer(1), b.bearer(1, INTERNET, None, IPV4)
    i = b.bring_up(ims)
    r = b.bring_up(b.net)
    b.wait(lambda: m.held, "table")
    pause(0.3)
    m.release()
    b.done(i)
    b.done(r)
    b.keep_internet()
    b.check(1, ims)
    locks = [c for c in m.commands if "EAPNLOCK" in c]
    if locks != ["AT+EAPNLOCK=1", "AT+EAPNLOCK=0"] * 2 or set(m.table) != {IMS, INTERNET}:
        raise Failed("%s, table %s" % (locks, list(m.table)))


def ims_table_kept(b):
    """Neither bearer writes the table again when it comes back, or for the other one."""
    b.internet()
    ims = b.bearer(1)
    b.done(b.bring_up(ims))
    b.slots[1].commands.clear()
    b.done(b.take_down(ims))
    b.done(b.bring_up(ims))
    b.done(b.take_down(b.net))
    b.done(b.bring_up(b.net))
    b.keep_internet()
    b.check(1, ims)
    b.none_sent(1, r"AT\+EAPN(SET|LOCK)")


def ims_table_refused(b):
    """The entry for IMS is not accepted: no activation, and the internet entry is there for the next connection."""
    b.internet()
    m = b.slots[1]
    b.slots[1].commands.clear()
    ims = b.bearer(1)
    for i, bad in enumerate(("+EAPNLOCK=1", '+EAPNSET="ims",1,"",""')):
        m.fail[bad] = "+CME ERROR: 100"
        b.done(b.bring_up(ims), error="APN")
        m.fail.clear()
    b.none_sent(1, r"AT\+EAPNACT")
    if [c for c in m.commands if "LOCK" in c][-1] != "AT+EAPNLOCK=0":
        raise Failed("table left locked")
    b.end()
    b.done(b.take_down(b.net))
    b.done(b.bring_up(b.net))
    b.keep_internet()
    if INTERNET not in m.table:
        raise Failed("table: %s" % m.table)


def ims_cancelled_in_the_table(b):
    """The table is the one of the internet bearer, too: written to the end before the attempt ends."""
    b.internet()
    m = b.slots[1]
    m.commands.clear()
    m.hold.add("+EAPNSET")
    ims = b.bearer(1)
    r = b.bring_up(ims)
    b.wait(lambda: m.held, "table")
    d = b.take_down(ims)
    pause(0.2)
    m.release()
    b.done(d)
    b.done(r, error=".")
    b.none_sent(1, r"AT\+EAPNACT")
    if set(m.table) != {IMS, INTERNET} or m.commands[-1] != "AT+EAPNLOCK=0":
        raise Failed("table %s, last command %s" % (m.table, m.commands[-1]))


def ims_cancelled_while_activating(b):
    b.internet()
    m = b.slots[1]
    m.hold.add('+EAPNACT=1,"ims"')
    m.cgev = "urc"
    ims = b.bearer(1)
    r = b.bring_up(ims)
    b.wait(lambda: m.held, "activation")
    d = b.take_down(ims)
    pause(0.2)
    m.release()
    b.done(d)
    b.done(r, error=".")
    pause(0.3)
    if m.apns() != [INTERNET] or len(b.sent(1, r"AT\+EAPNACT=0")) != 1:
        raise Failed("%s, %s" % (m.apns(), b.sent(1, r"AT\+EAPNACT")))


def ims_refused(b):
    """By the network, on both SIMs."""
    b.internet()
    for slot, code in ((1, 33), (2, 29), (2, 5752)):
        b.slots[slot].reject["ims"] = code
        ims = b.bearer(slot)
        b.done(b.bring_up(ims), 15, error=".")
        b.none_sent(slot, r"AT\+(EAPNACT|CGACT)=0")
        b.end()


def ims_release_refused(b):
    """AT+CGACT=0 would take down whatever has the id."""
    b.internet()
    m = b.slots[1]
    ims = b.bearer(1)
    for code in (5842, 53759):
        b.done(b.bring_up(ims), 20)
        m.release_error = code
        if code == 5842:
            del m.pdns[m.pdn(IMS).cid]
        b.done(b.take_down(ims))
        m.release_error = None
        b.none_sent(1, r"AT\+CGACT=0")
    b.done(b.bring_up(ims), 20)        # releases the PDN that is still there
    b.check(1, ims)


def ims_context_of_someone_else(b):
    """A PDN for IMS that the AT side did not set up: used together, found by its id and its earlier report."""
    b.internet()
    m = b.slots[2]
    p = m.pdns[4] = Pdn(2, 4, IMS, "ims", b.network.interface())
    m.foreign.add(4)
    b.network.report(p.ifup(), "+EIF: %d, mtu, 1400" % p.id)
    ims = b.bearer(2)
    b.done(b.bring_up(ims))
    b.check(2, ims, 4)
    other = b.slots[1].pdns[6] = Pdn(1, 6, IMS, "ims", b.network.interface())
    b.done(b.take_down(ims))
    if b.slots[1].pdns.get(6) is not other or b.sent(1, r"AT\+EAPNACT=0"):
        raise Failed("the PDN with the same APN on the other SIM is gone")


def ims_in_use_by_the_modem_side(b):
    """The APN is in use and nothing says that the PDN is an old one of ModemManager: an error, no release."""
    b.internet()
    m = b.slots[2]
    m.pdns[4] = Pdn(2, 4, IMS, "ims", b.network.interface())
    ims = b.bearer(2)
    b.done(b.bring_up(ims), error="5847")
    b.none_sent(2, r"AT\+(EAPNACT|CGACT)=0")


def ims_media_context(b):
    """The PDN is looked for next to a context for the media of a call: no APN there."""
    b.internet()
    m = b.slots[2]
    m.pdns[1] = Pdn(2, 1, "", "ims", b.network.interface())
    m.cgev = []
    m.details = lambda p: p.details() if p.apn else ""
    ims = b.bearer(2)
    b.done(b.bring_up(ims))
    b.check(2, ims, 2)


def ims_restart_during_a_call(b):
    """The radio stays on and both PDNs with it: each bearer releases its own old one."""
    b.internet()
    b.done(b.bring_up(b.bearer(1)))
    c = b.slots[1].call_in(calls.A)
    b.expect(call1="ringing-in")
    b.kept = None
    b.restart()
    b.use(1).end(c, 16)
    old = {p.apn: p.cid for p in b.modem.pdns.values()}
    if set(old) != {IMS, INTERNET}:
        raise Failed("PDNs after the restart: %s" % old)
    b.net, ims = b.bearer(1, INTERNET, None, IPV4), b.bearer(1)
    b.done(b.bring_up(b.net), 40)
    b.keep_internet()
    b.done(b.bring_up(ims), 40)
    b.check(1, ims)
    if b.sent(1, r"AT\+EAPNACT=0") != ["AT+EAPNACT=0,%d,1" % old[a] for a in (INTERNET, IMS)]:
        raise Failed("released: %s" % b.sent(1, r"AT\+EAPNACT=0"))


def ims_flight_mode(b):
    """Each modem object takes down its own bearers."""
    b.internet()
    one, two = b.bearer(1), b.bearer(2)
    b.done(b.bring_up(one))
    b.done(b.bring_up(two))
    b.use(2)
    b.done(b.request(b.path, MM + ".Modem", "Enable", GLib.Variant("(b)", (False,))))
    if b.on(two) or b.slots[2].pdns:
        raise Failed("still there: %s" % b.slots[2].apns())
    b.check(1, one)


def ims_renamed_internet(b):
    """The network gives the internet PDN another APN: with IMS around it still connects, and stays."""
    b.slots[1].change = lambda p: p.kind == "ims" or setattr(p, "reported", "renamed.invalid")
    ims = b.bearer(1)
    b.done(b.bring_up(ims))
    b.internet()
    b.slots[1].urc("+CGEV: NW PDN DEACT %d" % b.slots[1].pdn(INTERNET).cid)
    pause(0.5)
    b.check(1, ims)


def ims_registration(b):
    """AT+CIREG? of each SIM, in the queue with the others; nothing asks by itself."""
    b.internet()
    ims = b.bearer(2)
    b.done(b.bring_up(ims))
    for slot in b.slots:
        b.none_sent(slot, r"AT\+(CIREG|EIMS(?!CFG=1,0,0,0,0,1$))")

    def ask(one, two, want):
        b.slots[1].cireg, b.slots[2].cireg = one, two
        b.mmlog.flush()
        start = os.path.getsize(b.mmlog.name)
        os.kill(b.procs[1].pid, signal.SIGUSR2)

        def answers():
            with open(b.mmlog.name) as f:
                f.seek(start)
                return sorted(re.findall(r"TEST (slot .*)", f.read()))
        b.wait(lambda: len(answers()) == 2, "answers")
        if answers() != want:
            raise Failed("%s" % answers())
    ask("0,0", "2,1,00000005", ["slot 1: ok, registered no, voice no", "slot 2: ok, registered yes, voice yes"])
    ask("0,1", "0,x", ["slot 1: ok, registered yes, voice unknown", "slot 2: error, registered unknown, voice unknown"])
    b.slots[2].fail["+CIREG?"] = "+CME ERROR: 4"
    b.slots[1].hold.add("+EAPNACT")
    r = b.take_down(b.net)
    b.wait(lambda: b.slots[1].held, "command under way")
    b.kept = None
    b.slots[1].cireg = "0,0"
    os.kill(b.procs[1].pid, signal.SIGUSR2)
    pause(0.3)
    if len(b.sent(1, r"AT\+CIREG")) != 2:
        raise Failed("not in the queue")
    b.slots[1].release()
    b.done(r)
    b.wait(lambda: len(b.sent(1, r"AT\+CIREG")) == 3, "query after the command")
    if set(b.sent(1, r"AT\+CIREG") + b.sent(2, r"AT\+CIREG")) != {"AT+CIREG?"}:
        raise Failed("more than a query")


LOGIN1 = """<node><interface name="org.freedesktop.login1.Manager">
<method name="Inhibit"><arg type="s" direction="in"/><arg type="s" direction="in"/><arg type="s" direction="in"/>
<arg type="s" direction="in"/><arg type="h" direction="out"/></method>
<signal name="PrepareForSleep"><arg type="b"/></signal></interface></node>"""


def resume(b):
    """PDNs end while the device sleeps, with all reports lost, and another PDN has got the CID: the bearer ends."""
    inhibitors = []

    def inhibit(_bus, _sender, _path, _iface, _method, _args, call):
        fds = Gio.UnixFDList.new()
        r, w = os.pipe()
        inhibitors.append(r)
        fds.append(w)
        os.close(w)
        call.return_value_with_unix_fd_list(GLib.Variant("(h)", (0,)), fds)

    def sleep(on):
        b.bus.emit_signal(None, "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "PrepareForSleep",
                          GLib.Variant("(b)", (on,)))

    b.bus.register_object("/org/freedesktop/login1", Gio.DBusNodeInfo.new_for_xml(LOGIN1).interfaces[0], inhibit)
    b.dbus("/", "org.freedesktop.DBus", "RequestName", GLib.Variant("(su)", ("org.freedesktop.login1", 0)),
           "org.freedesktop.DBus")
    b.wait(lambda: inhibitors, "suspend support in ModemManager")
    b.internet()
    one, two = b.bearer(1), b.bearer(2)
    b.done(b.bring_up(one))
    b.done(b.bring_up(two))
    sleep(True)
    pause(0.5)
    p = b.slots[2].gone(IMS, cgev=False, eif=False)
    b.slots[2].pdns[p.cid] = Pdn(2, p.cid, "other", "default", b.network.interface())
    for s in b.slots.values():
        s.commands.clear()
    sleep(False)
    b.wait(lambda: not b.on(two), "end of the bearer on SIM 2", 10)
    b.wait(lambda: b.sent(1, r"AT\+CGCONTRDP=%d$" % b.slots[1].pdn(IMS).cid), "check on SIM 1", 10)
    pause(0.5)
    b.check(1, one)
    if p.id not in b.downs():
        raise Failed("confirmed as down: %s" % b.downs())
    b.none_sent(2, r"AT\+(EAPNACT|CGACT)=")


def run_one(build, name, verbose, keep):
    b, error = Bench(build, name, verbose, keep), None
    b.options = ["--test-quick-suspend-resume"] if name == "resume" else []
    b.slots[2].mnc = 3 if name == "ims_operators_three_digits" else 2
    try:
        b.begin()
        globals()[name](b)
        b.end()
    except (Failed, GLib.Error, AttributeError) as e:
        error = str(e)
    finally:
        b.close()
    return error


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("build")
    p.add_argument("-v", action="store_true", help="show the AT traffic")
    p.add_argument("-j", type=int, default=6, help="scenarios at the same time (default 6)")
    p.add_argument("--keep", help="write AT traffic (.at) and log (.mm) of every scenario to this directory")
    p.add_argument("scenario", nargs="*")
    a = p.parse_args()
    names = a.scenario or [n for n in globals() if n.startswith("ims_")]
    failed, start = 0, time.monotonic()
    with concurrent.futures.ProcessPoolExecutor(a.j) as pool:
        jobs = [pool.submit(run_one, os.path.abspath(a.build), n, a.v, a.keep) for n in names]
        for name, job in zip(names, jobs):
            error = job.result()
            failed += bool(error)
            print("FAILED %s: %s" % (name, error) if error else "ok     " + name, flush=True)
    print("%d of %d failed, %.0f s" % (failed, len(names), time.monotonic() - start))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
