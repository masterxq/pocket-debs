#!/usr/bin/python3
# SPDX-License-Identifier: MIT
"""Tests for q6voiced against a simulated ModemManager and a stand-in for ALSA (alsa.c): when are the devices of a call open?

usage: run.py <q6voiced> <alsa.so> [--patches FILE] [-v] [scenario...]

Each scenario has a D-Bus daemon of its own. The modem objects come back after a restart one by one, and without an object for a call
that goes on, as with the modem of the OnePlus 6. --patches names a list of the patches the program was built with: what needs one that
is not in it is reported, but does not fail the run.

alsa.so: cc -shared -fPIC -o alsa.so alsa.c
"""

import argparse
import concurrent.futures
import os
import subprocess
import sys
import tempfile
import time

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

MM = "org.freedesktop.ModemManager1"
ROOT = "/org/freedesktop/ModemManager1"
IMS = "io.github.masterxq.ModemManager1.Modem.Ims"
FAILED, ENABLED, REGISTERED = -1, 3, 8      # MMModemState
UNKNOWN, DIALING, ACTIVE, TERMINATED = 0, 1, 4, 7       # MMCallState
NEEDS = {"lost": "lost-calls", "lost_other_sim": "lost-calls", "open_again": "lost-calls"}
BUS = """<busconfig><listen>unix:path=%s</listen><auth>EXTERNAL</auth><policy context="default"><allow send_destination="*" eavesdrop="true"/>
<allow eavesdrop="true"/><allow own="*"/></policy></busconfig>"""


class Manager(dbus.service.Object):
    def __init__(self, bus):
        super().__init__(bus, ROOT)
        self.modems = {n: {"state": REGISTERED, "access": "none", "calls": []} for n in (1, 2)}
        self.asked = 0

    @dbus.service.method("org.freedesktop.DBus.ObjectManager", out_signature="a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        self.asked += 1
        objects = {}
        for n, m in self.modems.items():
            o = objects["%s/Modem/%d" % (ROOT, n)] = {
                MM + ".Modem": dbus.Dictionary({"State": dbus.Int32(m["state"]), "PrimarySimSlot": dbus.UInt32(n),
                                                "AccessTechnologies": dbus.UInt32(1 << 14)}, signature="sv"),
                MM + ".Modem.Voice": dbus.Dictionary({"Calls": dbus.Array(m["calls"], signature="o")}, signature="sv")}
            if m["access"]:
                o[IMS] = dbus.Dictionary({"CallAccess": m["access"]}, signature="sv")
        return dbus.Dictionary(objects, signature="oa{sa{sv}}")


class Call(dbus.service.Object):
    def __init__(self, bus, number):
        self.path = "%s/Call/%d" % (ROOT, number)
        super().__init__(bus, self.path)

    @dbus.service.signal(MM + ".Call", signature="iiu")
    def StateChanged(self, old, new, reason):
        pass


class Test:
    def __init__(self, program, alsa):
        self.dir = tempfile.mkdtemp(prefix="q6voiced-")
        address, self.broken, self.problems = self.dir + "/bus", self.dir + "/broken", []
        with open(self.dir + "/bus.conf", "w") as f:
            f.write(BUS % address)
        self.daemon = subprocess.Popen(["dbus-daemon", "--nofork", "--config-file=" + self.dir + "/bus.conf"])
        while not os.path.exists(address):
            time.sleep(.01)
        self.bus = dbus.bus.BusConnection("unix:path=" + address)
        self.manager = Manager(self.bus)
        self.modems = self.manager.modems
        self.call, self.other = Call(self.bus, 0), Call(self.bus, 1)
        self.come()
        self.program = subprocess.Popen([program, "hw:0,6"], stdout=open(self.dir + "/out", "w"), stderr=subprocess.STDOUT,
                                        env={**os.environ, "LD_PRELOAD": os.path.abspath(alsa), "ALSA_BROKEN": self.broken,
                                             "DBUS_SYSTEM_BUS_ADDRESS": "unix:path=" + address})
        self.wait(.5)

    def wait(self, seconds):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            GLib.MainContext.default().iteration(False)
            time.sleep(.01)

    def output(self):
        with open(self.dir + "/out") as f:
            return f.read()

    def devices(self, count, what):
        text = self.output()
        n = text.count("TEST open") - text.count("TEST close")
        self.expect(n == count, "%s: %d devices open, expected %d" % (what, n, count))

    def expect(self, good, text):
        if not good:
            self.problems.append(text)

    def quiet(self, seconds, what):
        before = self.manager.asked
        self.wait(seconds)
        self.expect(self.manager.asked == before, "%s: ModemManager asked %d times" % (what, self.manager.asked - before))

    def talk(self, modem=1):
        self.modems[modem]["calls"].append(self.call.path)
        self.change(self.call, UNKNOWN, DIALING)
        self.change(self.call, DIALING, ACTIVE)

    def change(self, call, old, new):
        call.StateChanged(old, new, 1)
        self.wait(.3)

    def come(self):
        self.bus.request_name(MM)

    def go(self):
        for m in self.modems.values():
            m["calls"].clear()
        self.bus.release_name(MM)
        self.wait(.5)

    def close(self):
        self.expect(self.program.poll() is None, "q6voiced ended")
        self.program.kill()
        self.daemon.kill()


def normal(t):
    t.talk()
    t.devices(2, "in the call")
    t.quiet(7, "in the call")
    t.change(t.call, ACTIVE, TERMINATED)
    t.devices(0, "after it")
    t.quiet(6, "at rest")


def lost(t):
    """The call goes on, and ModemManager has no object for it."""
    t.talk()
    t.go()
    t.devices(2, "without ModemManager")
    t.modems[1].update(state=ENABLED, access="none")
    t.come()
    t.wait(6)
    t.devices(2, "the calls are not read yet")
    t.modems[1].update(state=REGISTERED, access="unknown")
    t.wait(6)
    t.devices(2, "the call goes on")
    t.modems[1]["access"] = "none"
    t.wait(6)
    t.devices(0, "after its end")
    t.quiet(6, "at rest")


def lost_other_sim(t):
    """A call on SIM 2. Only modem 1 is back at first, modem 2 comes later and is not ready yet."""
    t.talk(2)
    t.go()
    modem = t.modems.pop(2)
    t.come()
    t.wait(11)
    t.devices(2, "the modem of the call is missing")
    modem.update(state=FAILED, access="none")
    t.modems[2] = modem
    t.wait(6)
    t.devices(2, "it is not ready")
    modem.update(state=REGISTERED, access="unknown")
    t.wait(6)
    t.devices(2, "the call goes on")
    modem["access"] = "none"
    t.wait(6)
    t.devices(0, "after its end")


def other_manager(t):
    """A ModemManager that cannot tell: everything stays until the next call is over."""
    for m in t.modems.values():
        m["access"] = None
    t.talk()
    t.go()
    t.come()
    t.wait(6)
    t.devices(2, "the call may go on")
    t.quiet(6, "nothing to learn")
    t.change(t.other, UNKNOWN, ACTIVE)
    t.change(t.other, ACTIVE, TERMINATED)
    t.devices(0, "after the next call")


def call_while_lost(t):
    t.talk()
    t.go()
    t.modems[1]["access"] = "unknown"
    t.come()
    t.wait(1)
    t.change(t.other, UNKNOWN, ACTIVE)
    t.wait(6)
    t.devices(2, "in the new call")
    t.change(t.other, ACTIVE, TERMINATED)
    t.devices(0, "after it")


def open_again(t):
    """The device cannot be opened at first: again, but not for ever."""
    open(t.broken, "w").close()
    t.talk()
    t.devices(0, "broken")
    t.wait(1.5)
    os.unlink(t.broken)
    t.wait(1.5)
    t.devices(2, "the next attempt")
    t.change(t.call, ACTIVE, TERMINATED)
    t.devices(0, "after the call")
    open(t.broken, "w").close()
    t.change(t.other, UNKNOWN, DIALING)
    t.wait(13)
    attempts = t.output().count("Failed to open tx")
    t.change(t.other, DIALING, TERMINATED)
    t.wait(1.5)
    t.expect(10 <= attempts <= 16 and t.output().count("Failed to open tx") == attempts, "%d attempts" % attempts)


SCENARIOS = [normal, lost, lost_other_sim, other_manager, call_while_lost, open_again]


def one(program, alsa, name):
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    test = Test(program, alsa)
    try:
        globals()[name](test)
    except Exception as e:      # the other scenarios go on
        test.problems.append("%s: %s" % (type(e).__name__, e))
    test.close()
    return test.problems, test.output()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("program")
    p.add_argument("alsa")
    p.add_argument("--patches", help="file with the names of the patches")
    p.add_argument("-v", action="store_true", help="show what q6voiced prints")
    p.add_argument("scenario", nargs="*", default=[f.__name__ for f in SCENARIOS])
    a = p.parse_args()
    patches = open(a.patches).read() if a.patches else None
    failed = 0
    with concurrent.futures.ProcessPoolExecutor(len(a.scenario), max_tasks_per_child=1) as pool:
        for name, (problems, output) in zip(a.scenario, pool.map(one, *zip(*[(a.program, a.alsa, n) for n in a.scenario]))):
            later = problems and patches is not None and NEEDS.get(name, "") not in patches
            failed += bool(problems) and not later
            print("%-7s%s%s" % ("later" if later else "FAILED" if problems else "ok", name, ": " + "; ".join(problems) if problems else ""))
            if a.v:
                print(output)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
