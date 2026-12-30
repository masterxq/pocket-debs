#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests for two bearers at once, internet and IMS, with the plugin mtk-eccci and a simulated modem.

usage: run.py <build directory of ../calls/build.sh> [-v] [-j N] [--keep DIR] [scenario...]

Uses the simulated modem and the test bench of ../calls/run.py; see there. The PDN commands and reports have the form the
plugin knows from the device. The second bearer stands for the data context of an IMS service: another client that has
a bearer of its own. All APNs and addresses are invented. NetworkManager on top of it: ../../../network-manager/tests/bearers.
"""

import argparse
import concurrent.futures
import importlib.util
import os
import re
import sys

from gi.repository import GLib

sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location("calls", os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                                    "../calls/run.py"))
calls = importlib.util.module_from_spec(spec)
spec.loader.exec_module(calls)
Failed, pause, MM = calls.Failed, calls.pause, calls.MM
DISABLED, REGISTERED, CONNECTED = 3, 8, 11  # MMModemState
INTERNET, IMS = "internet.invalid", "ims"


class Modem(calls.Modem):
    """PDNs: the lowest free id, and the lowest free ccmni as interface."""

    def __init__(self, tag, log):
        super().__init__(tag, log)
        self.names += ["ccmni%d" % i for i in range(4)]
        self.pdns, self.count = {}, 0   # id -> (APN, id of the interface)
        self.barred = None              # APN the network does not give
        self.registered = True
        self.permitted = True           # AT+EDALLOW

    def apns(self):
        return sorted(apn for apn, _ in self.pdns.values())

    def run(self, cmd):
        m = re.match(r'\+EAPNACT=1,"([^"]*)"', cmd)
        if m:
            cid = next(i for i in range(8) if i not in self.pdns)
            net = next(i for i in range(8) if i not in [n % 100 for _, n in self.pdns.values()])
            self.count += 1
            self.pdns[cid] = (m.group(1), 100 * self.count + net)
            return '+CGEV: ME PDN ACT %d\r\n\r\n+EIF: %d, ifup, 1, "192.0.2.%d", ""\r\n\r\n+EIF: %d, mtu, 1500' % (
                cid, self.pdns[cid][1], 10 + cid, self.pdns[cid][1])
        m = re.match(r"\+EAPNACT=0,(\d+),1", cmd)
        if m:
            del self.pdns[int(m.group(1))]
            return "+CGEV: ME PDN DEACT " + m.group(1)
        if not self.registered and re.fullmatch(r"\+C(G|E)?REG\?", cmd):
            return cmd[:-1] + ": 2,2"
        if cmd == "+CRSM=176,12258,0,0,10":     # the number of the SIM, asked again for 3 s without it
            return '+CRSM: 144,0,"98100100000000000001"'
        if cmd == "+CGDCONT=?":
            return "\r\n".join('+CGDCONT: (0-15),"%s",,,(0),(0)' % t for t in ("IP", "IPV6", "IPV4V6"))
        if cmd == "+CGACT?":
            return "\r\n".join("+CGACT: %d,%d" % (i, i in self.pdns) for i in range(8))
        m = re.match(r'\+EPDN=(\d+),"addr"', cmd)
        if m:
            return '+EPDN: %s,"addr",1,"192.0.2.%d"' % (m.group(1), 10 + int(m.group(1)))
        m = re.match(r"\+CGCONTRDP=(\d+)", cmd)
        if m:
            return '+CGCONTRDP: %s,5,"%s.mnc001.mcc001.gprs","192.0.2.%d","","192.0.2.53"' % (
                m.group(1), self.pdns[int(m.group(1))][0], 10 + int(m.group(1)))
        if re.match(r"\+CFUN=[04]", cmd):
            self.pdns.clear()
        return super().run(cmd)

    def command(self, ch, line):
        m = re.match(r'AT\+EAPNACT=(?:0,(\d+),1|1,"([^"]*)")', line)
        refused = m and (int(m.group(1)) not in self.pdns if m.group(1) else m.group(2) in self.apns())
        self.fail = {line[2:]: "+CME ERROR: %d" % (5842 if m.group(1) else 5847)} if refused else {}
        if m and self.barred and m.group(2) == self.barred:
            self.fail = {line[2:]: "+CME ERROR: 33"}
        if line == "AT+EDALLOW=1" and not self.permitted:
            self.fail = {line[2:]: "+CME ERROR: 4117"}
        super().command(ch, line)

    def register(self, on):
        """The PDNs stay, as in a short gap of the network."""
        self.registered = on
        self.urc(*["+%s: %d" % (r, 1 if on else 2) for r in ("CREG", "CGREG", "CEREG")])

    def lost(self, apn):
        """The network takes the PDN away."""
        cid = next(i for i, (a, _) in self.pdns.items() if a == apn)
        _, interface = self.pdns.pop(cid)
        self.urc("+CGEV: NW PDN DEACT %d" % cid, "+EIF: %d, ifdown, 0" % interface)


calls.Modem = Modem     # Bench creates it


class Bench(calls.Bench):
    device_id = "mtk-eccci-sim1"    # the data SIM

    def begin(self):
        super().begin()
        self.modem_states = []
        self.bus.signal_subscribe(MM, MM + ".Modem", "StateChanged", None, None, 0, self.modem_changed)

    def modem_changed(self, _c, _s, _path, _i, _signal, args):
        self.modem_states.append(args.unpack()[1])
        self.log("     ** modem state %d -> %d" % args.unpack()[:2])

    def done(self, request, seconds=10, error=None):
        self.wait(lambda: request, "answer", seconds)
        if not re.search(error, request[0]) if error else request[0] != "ok":
            raise Failed("answer: " + request[0])

    def simple(self, method, args):
        return self.request(self.path, MM + ".Modem.Simple", method, args)

    def connect(self, apn=INTERNET):
        return self.simple("Connect", GLib.Variant("(a{sv})", ({"apn": GLib.Variant("s", apn), "ip-type": GLib.Variant("u", 1)},)))

    def disconnect(self, path):
        return self.simple("Disconnect", GLib.Variant("(o)", (path,)))

    def service(self):
        """The bearer of the IMS service, made and connected without the Simple interface."""
        path = self.dbus(self.path, MM + ".Modem", "CreateBearer", GLib.Variant("(a{sv})", (
            {"apn": GLib.Variant("s", IMS), "apn-type": GLib.Variant("u", 1 << 2), "ip-type": GLib.Variant("u", 1)},)))[0]
        self.done(self.request(path, MM + ".Bearer", "Connect"))
        return path

    def bearers(self):
        """APN -> path"""
        return {self.prop(p, MM + ".Bearer", "Properties")["apn"]: p for p in self.prop(self.path, MM + ".Modem", "Bearers")}

    def connected(self):
        return sorted(apn for apn, p in self.bearers().items() if self.prop(p, MM + ".Bearer", "Connected"))

    def both(self):
        self.done(self.connect())
        self.service()
        self.up(IMS, INTERNET)
        self.modem.commands.clear()
        self.modem_states.clear()

    def up(self, *apns, state=None):
        """Exactly these are connected: in ModemManager, in the modem, and nothing changes any more."""
        apns = sorted(apns)
        try:
            self.wait(lambda: self.connected() == apns and self.modem.apns() == apns, "")
            pause(0.7)
            self.wait(lambda: self.connected() == apns and self.modem.apns() == apns, "", 0)
        except Failed as e:
            if "ended" in str(e):
                raise
            raise Failed("expected %s, ModemManager has %s, the modem %s" % (apns, self.connected(), self.modem.apns())) from None
        if self.prop(self.path, MM + ".Modem", "State") != (state or (CONNECTED if apns else REGISTERED)):
            raise Failed("modem state %d" % self.prop(self.path, MM + ".Modem", "State"))

    def released(self, number):
        sent = [c for c in self.modem.commands if c.startswith("AT+EAPNACT=0")]
        if len(sent) != number:
            raise Failed("released: %s" % sent)

    def unseen(self):
        if self.modem_states:
            raise Failed("modem states: %s" % self.modem_states)


def simple_disconnect_one(b):
    b.both()
    b.done(b.disconnect(b.bearers()[INTERNET]))
    b.up(IMS)
    b.released(1)
    b.unseen()
    b.done(b.connect())
    b.up(IMS, INTERNET)
    b.done(b.disconnect(b.bearers()[IMS]))
    b.up(INTERNET)


def simple_disconnect_all(b):
    b.both()
    b.done(b.disconnect("/"))
    b.up()
    b.released(2)


def simple_disconnect_unknown(b):
    b.both()
    b.done(b.disconnect(MM_PATH + "/Bearer/99"), error="not found")
    b.up(IMS, INTERNET)
    b.released(0)


def bearer_disconnect(b):
    b.both()
    b.done(b.request(b.bearers()[INTERNET], MM + ".Bearer", "Disconnect"))
    b.up(IMS)
    b.released(1)


def bearer_delete(b):
    b.both()
    b.done(b.request(b.path, MM + ".Modem", "DeleteBearer", GLib.Variant("(o)", (b.bearers()[INTERNET],))))
    b.up(IMS)
    b.released(1)


def one_while_connecting(b):
    b.service()
    b.modem.hold.add('+EAPNACT=1,"%s"' % INTERNET)
    r = b.connect()
    b.wait(lambda: b.modem.held, "activation")
    d = b.disconnect(b.bearers()[INTERNET])
    pause(0.2)
    b.modem.release()
    b.done(d)
    b.done(r, error=".")
    b.up(IMS)


def radio_off(b):
    b.both()
    b.done(b.request(b.path, MM + ".Modem", "Enable", GLib.Variant("(b)", (False,))))
    b.up(state=DISABLED)
    b.released(2)


def network_takes_internet(b):
    """The other bearer stays, and so does the state of the modem: who wants to know has to watch the bearer."""
    b.both()
    b.modem.lost(INTERNET)
    b.up(IMS)
    b.unseen()


def network_takes_ims(b):
    b.both()
    b.modem.lost(IMS)
    b.up(INTERNET)
    b.unseen()


def network_detaches(b):
    b.both()
    b.modem.pdns.clear()
    b.modem.urc("+CGEV: NW DETACH")
    b.up()


def restart_during_a_call(b):
    """The radio stays on and the PDNs with it: only the one of the connection wanted is released and made anew."""
    b.both()
    c = b.modem.call_in(calls.A)
    b.expect(call1="ringing-in")
    b.restart()
    b.modem.end(c, 16)
    if b.modem.apns() != [IMS, INTERNET]:
        raise Failed("PDNs after the restart: %s" % b.modem.apns())
    b.done(b.connect(), 30)
    b.released(1)
    if b.connected() != [INTERNET] or b.modem.apns() != [IMS, INTERNET]:
        raise Failed("ModemManager has %s, the modem %s" % (b.connected(), b.modem.apns()))


MM_PATH = "/org/freedesktop/ModemManager1"


def run_one(build, name, verbose, keep):
    b, error = Bench(build, name, verbose, keep), None
    try:
        b.begin()
        globals()[name](b)
    except (Failed, GLib.Error) as e:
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
    names = a.scenario or [n for n in globals() if re.match("(simple|bearer|one|radio|network|restart)_", n)]
    failed = 0
    with concurrent.futures.ProcessPoolExecutor(a.j) as pool:
        jobs = [pool.submit(run_one, os.path.abspath(a.build), n, a.v, a.keep) for n in names]
        for name, job in zip(names, jobs):
            error = job.result()
            failed += bool(error)
            print("FAILED %s: %s" % (name, error) if error else "ok     " + name, flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
