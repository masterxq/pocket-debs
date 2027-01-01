#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Received messages of a phone with two SIMs: the daemon of Spacebar against a simulated ModemManager.

usage: run.py <spacebar-daemon> [-v] [scenario...]

Every scenario has buses, a home and a daemon of its own. Messages that came while ModemManager or the daemon was away
are on the modems when they are back; ModemManager lists them then and does not report them as new.
"""

import argparse
import os
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import time

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

MM, ROOT = "org.freedesktop.ModemManager1", "/org/freedesktop/ModemManager1"
MODEM, MESSAGING, SMS, SIM = MM + ".Modem", MM + ".Modem.Messaging", MM + ".Sms", MM + ".Sim"
PROPERTIES, OBJECTS = "org.freedesktop.DBus.Properties", "org.freedesktop.DBus.ObjectManager"
BUS = """<busconfig><listen>unix:path=%s</listen><auth>EXTERNAL</auth><policy context="default"><allow send_destination="*"/>
<allow receive_sender="*"/><allow own="*"/></policy></busconfig>"""
# Errors that are known and open: shown, and no reason to stop a change. An entry goes with the correction.
KNOWN = {n: "messages that came while ModemManager was away stay on the modem until the daemon starts anew: a modem with the path of the one "
            "before, and every second modem, is added without a look at its messages"
         for n in ("first_sim_modemmanager_away", "both_sims_modemmanager_away", "modemmanager_away_mobile_data")}


class Object(dbus.service.Object):
    def __init__(self, mm, path, **interfaces):
        self.mm, self.path, self.interfaces = mm, path, interfaces
        super().__init__(mm.bus, path)
        mm.objects[path] = self

    def all(self):
        return {n.replace("_", "."): dbus.Dictionary(p, signature="sv") for n, p in self.interfaces.items()}

    @dbus.service.method(PROPERTIES, "s", "a{sv}")
    def GetAll(self, interface):
        return self.all().get(interface, dbus.Dictionary({}, signature="sv"))

    @dbus.service.method(PROPERTIES, "ss", "v")
    def Get(self, interface, name):
        return self.all()[interface][name]

    @dbus.service.signal(MESSAGING, "ob")
    def Added(self, path, received):
        pass

    @dbus.service.signal(PROPERTIES, "sa{sv}as")
    def PropertiesChanged(self, interface, changed, invalidated):
        pass

    @dbus.service.signal(MODEM, "iiu")
    def StateChanged(self, old, new, reason):
        pass

    def connected(self):
        self.interfaces[MODEM]["State"] = dbus.Int32(11)
        self.PropertiesChanged(MODEM, {"State": dbus.Int32(11)}, [])
        self.StateChanged(8, 11, 1)

    @dbus.service.method(MESSAGING, "", "ao")
    def List(self):
        return dbus.Array(self.interfaces[MESSAGING]["Messages"], signature="o")

    @dbus.service.method(MESSAGING, "o", "")
    def Delete(self, path):
        self.interfaces[MESSAGING]["Messages"].remove(path)


class ModemManager(dbus.service.Object):
    """One run of the service, with the messages that are on the modems: slot -> texts"""

    def __init__(self, address, stored):
        self.bus, self.objects, self.count = dbus.bus.BusConnection(address), {}, 0
        super().__init__(self.bus, ROOT)
        self.name = dbus.service.BusName(MM, self.bus)
        for slot in 1, 2:
            sim = "%s/SIM/%d" % (ROOT, slot)
            Object(self, sim, **{SIM: {"SimIdentifier": "890010000000000000%d" % slot, "Imsi": "00101000000000%d" % slot, "OperatorName": "Test"}})
            paths = dbus.Array([self.sms(t) for t in stored.get(slot, [])], signature="o")
            Object(self, "%s/Modem/%d" % (ROOT, slot), **{
                MODEM: {"State": dbus.Int32(8), "Device": "/simulated%d" % slot, "Sim": dbus.ObjectPath(sim), "PrimarySimSlot": dbus.UInt32(1),
                        "SimSlots": dbus.Array([dbus.ObjectPath(sim)], signature="o"), "OwnNumbers": dbus.Array([], signature="s")},
                MODEM + ".Modem3gpp": {"RegistrationState": dbus.UInt32(1), "OperatorCode": "00101"},
                MESSAGING: {"Messages": paths, "SupportedStorages": dbus.Array([1], signature="u"), "DefaultStorage": dbus.UInt32(1)}})

    def sms(self, text):
        self.count += 1
        return dbus.ObjectPath(Object(self, "%s/SMS/%d" % (ROOT, self.count), **{SMS: {
            "State": dbus.UInt32(3), "PduType": dbus.UInt32(1), "Number": "+4930123401", "Text": text, "Data": dbus.Array([], signature="y"),
            "SMSC": "", "Class": dbus.Int32(-1), "Storage": dbus.UInt32(1), "Timestamp": "2026-01-01T12:00:%02d+01:00" % self.count}}).path)

    @dbus.service.method(OBJECTS, "", "a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        return dbus.Dictionary({dbus.ObjectPath(p): o.all() for p, o in self.objects.items() if "/Modem/" in p}, signature="oa{sa{sv}}")

    @dbus.service.signal(OBJECTS, "oa{sa{sv}}")
    def InterfacesAdded(self, path, interfaces):
        pass

    def publish(self):
        for p, o in list(self.objects.items()):
            if "/Modem/" in p:
                self.InterfacesAdded(dbus.ObjectPath(p), o.all())

    def receive(self, slot, text):
        modem = self.objects["%s/Modem/%d" % (ROOT, slot)]
        path = self.sms(text)
        modem.interfaces[MESSAGING]["Messages"].append(path)
        modem.Added(path, True)


class Bench:
    def __init__(self, daemon):
        self.program, self.dir, self.processes, self.mm = daemon, tempfile.mkdtemp(prefix="spacebar-"), {}, None
        for bus in "system", "session":
            with open(self.dir + "/" + bus + ".conf", "w") as f:
                f.write(BUS % (self.dir + "/" + bus))
            p = subprocess.Popen(["dbus-daemon", "--config-file", f.name, "--nofork", "--print-address=1"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
            p.stdout.readline()
            self.processes[bus] = p

    def service(self, **stored):
        self.mm = ModemManager("unix:path=" + self.dir + "/system", {int(k[3:]): v for k, v in stored.items()})
        self.mm.publish()

    def service_gone(self):
        self.mm.bus.close()

    def daemon(self):
        self.log = open(self.dir + "/daemon.log", "a")
        self.processes["daemon"] = subprocess.Popen([self.program], stdout=self.log, stderr=self.log, env={
            "PATH": os.environ["PATH"], "LANG": "C.UTF-8", "HOME": self.dir, "XDG_RUNTIME_DIR": self.dir, "QT_QPA_PLATFORM": "offscreen",
            "QT_FORCE_STDERR_LOGGING": "1", "DBUS_SYSTEM_BUS_ADDRESS": "unix:path=" + self.dir + "/system",
            "DBUS_SESSION_BUS_ADDRESS": "unix:path=" + self.dir + "/session"})

    def texts(self):
        for root, _, files in os.walk(self.dir + "/.local/share"):
            for f in files:
                if f.endswith(".sqlite"):
                    database = sqlite3.connect("file:%s?mode=ro" % os.path.join(root, f), uri=True)
                    try:
                        return sorted(r[0] for r in database.execute("SELECT text FROM Messages"))
                    except sqlite3.Error:
                        return []
                    finally:
                        database.close()
        return []

    def expect(self, *texts, seconds=8):
        end = time.monotonic() + seconds
        while self.texts() != sorted(texts):
            if self.processes["daemon"].poll() is not None:
                return "the daemon ended (%s)" % self.processes["daemon"].returncode
            if time.monotonic() > end:
                return "messages: %s, expected %s" % (self.texts(), sorted(texts))
            pause(0.05)
        pause(0.5)
        return None if self.texts() == sorted(texts) else "messages: %s, expected %s" % (self.texts(), sorted(texts))

    def close(self):
        for p in reversed(list(self.processes.values())):
            p.kill()
            p.wait()
        shutil.rmtree(self.dir)


def pause(seconds):
    loop = GLib.MainLoop()
    GLib.timeout_add(int(seconds * 1000), loop.quit)
    loop.run()


def both_sims(b):
    """On the modems at the start, and new ones."""
    b.service(sim1=["one"], sim2=["two"])
    b.daemon()
    error = b.expect("one", "two")
    if not error:
        b.mm.receive(1, "three")
        b.mm.receive(2, "four")
        error = b.expect("one", "two", "three", "four")
    return error


def first_sim_modemmanager_away(b):
    b.service()
    b.daemon()
    pause(1.5)
    b.service_gone()
    pause(1)
    b.service(sim1=["one"])
    return b.expect("one")


def both_sims_modemmanager_away(b):
    """ModemManager starts anew, and the messages came meanwhile."""
    b.service()
    b.daemon()
    pause(1.5)
    b.service_gone()
    pause(1)
    b.service(sim1=["one"], sim2=["two"])
    return b.expect("one", "two")


def modemmanager_away_mobile_data(b):
    """The same, and after that the connection for mobile data comes back, with the first SIM."""
    b.service()
    b.daemon()
    pause(1.5)
    b.service_gone()
    pause(1)
    b.service(sim1=["one"], sim2=["two"])
    pause(1)
    b.mm.objects[ROOT + "/Modem/1"].connected()
    return b.expect("one", "two")


def new_after_modemmanager_away(b):
    """What comes after the restart."""
    b.service()
    b.daemon()
    pause(1.5)
    b.service_gone()
    pause(1)
    b.service()
    pause(1)
    b.mm.receive(1, "one")
    b.mm.receive(2, "two")
    return b.expect("one", "two")


SCENARIOS = {f.__name__: f for f in (both_sims, first_sim_modemmanager_away, both_sims_modemmanager_away, modemmanager_away_mobile_data,
                                      new_after_modemmanager_away)}


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("daemon")
    a.add_argument("-v", action="store_true", help="show the log of the daemon")
    a.add_argument("scenario", nargs="*", help=", ".join(SCENARIOS))
    a = a.parse_args()
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    failed = 0
    for name in a.scenario or SCENARIOS:
        b = Bench(a.daemon)
        try:
            error = SCENARIOS[name](b)
            if a.v:
                with open(b.dir + "/daemon.log") as f:
                    print(f.read())
        finally:
            b.close()
        failed += bool(error) and name not in KNOWN
        print("%-6s %s%s" % ("ok" if not error else "known" if name in KNOWN else "FAILED", name, ": " + error if error else
                             " (listed as known: take it out)" if name in KNOWN else ""), flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
