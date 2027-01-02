#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Received messages of a phone with two SIMs: the daemon of Spacebar against a simulated ModemManager.

usage: run.py <spacebar-daemon> [-v] [scenario...]

Every scenario has buses, a home and a daemon of its own. What came while the daemon was away is in the list of the modem;
what came while ModemManager was away is reported as received, once ModemManager has enabled the modem and read it.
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
KNOWN = {}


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

    @dbus.service.signal(MESSAGING, "o")
    def Deleted(self, path):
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
        if self.mm.keeps:
            raise dbus.DBusException("the modem does not do it", name=MM + ".Error.Core.Failed")
        if path not in self.interfaces[MESSAGING]["Messages"]:
            raise dbus.DBusException("no such message", name=MM + ".Error.Core.NotFound")
        self.interfaces[MESSAGING]["Messages"].remove(path)
        self.Deleted(path)


class ModemManager(dbus.service.Object):
    """One run of the service, with the messages that are on the modems: slot -> texts"""

    def __init__(self, address, stored, slots, identifier):
        self.bus, self.objects, self.count, self.keeps, self.slots = dbus.bus.BusConnection(address), {}, 0, False, set(slots)
        super().__init__(self.bus, ROOT)
        self.name = dbus.service.BusName(MM, self.bus)
        for slot in 1, 2:
            sim = "%s/SIM/%d" % (ROOT, slot)
            Object(self, sim, **{SIM: {"SimIdentifier": identifier and identifier % slot, "Imsi": "00101000000000%d" % slot, "OperatorName": "Test"}})
            paths = dbus.Array([self.sms(t) for t in stored.get(slot, [])], signature="o")
            Object(self, "%s/Modem/%d" % (ROOT, slot), **{
                MODEM: {"State": dbus.Int32(8), "Device": "/simulated%d" % slot, "Sim": dbus.ObjectPath(sim), "PrimarySimSlot": dbus.UInt32(1),
                        "SimSlots": dbus.Array([dbus.ObjectPath(sim)], signature="o"), "OwnNumbers": dbus.Array([], signature="s")},
                MODEM + ".Modem3gpp": {"RegistrationState": dbus.UInt32(1), "OperatorCode": "00101"},
                MESSAGING: {"Messages": paths, "SupportedStorages": dbus.Array([1], signature="u"), "DefaultStorage": dbus.UInt32(1)}})

    def sms(self, text, second=None, state=3):
        self.count += 1
        return dbus.ObjectPath(Object(self, "%s/SMS/%d" % (ROOT, self.count), **{SMS: {
            "State": dbus.UInt32(state), "PduType": dbus.UInt32(1), "Number": "+4930123401",
            "Text": "" if isinstance(text, bytes) else text, "Data": dbus.Array(text if isinstance(text, bytes) else b"", signature="y"),
            "SMSC": "", "Class": dbus.Int32(-1), "Storage": dbus.UInt32(1),
            "Timestamp": second if isinstance(second, str) else "2026-01-01T12:00:%02d+01:00" % (self.count if second is None else second)}}).path)

    @dbus.service.method(OBJECTS, "", "a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        return dbus.Dictionary({dbus.ObjectPath(p): o.all() for p, o in self.objects.items()
                                if "/Modem/" in p and int(p[-1]) in self.slots}, signature="oa{sa{sv}}")

    @dbus.service.signal(OBJECTS, "oa{sa{sv}}")
    def InterfacesAdded(self, path, interfaces):
        pass

    def publish(self, *slots):
        self.slots.update(slots)
        for p, o in list(self.objects.items()):
            if "/Modem/" in p and int(p[-1]) in slots:
                self.InterfacesAdded(dbus.ObjectPath(p), o.all())

    def left(self):
        return sum(len(o.interfaces[MESSAGING]["Messages"]) for o in self.objects.values() if MESSAGING in o.interfaces)

    def receive(self, slot, text, second=None, state=3):
        modem = self.objects["%s/Modem/%d" % (ROOT, slot)]
        path = self.sms(text, second, state)
        modem.interfaces[MESSAGING]["Messages"].append(path)
        modem.Added(path, True)
        return self.objects[path]


class Bench:
    def __init__(self, daemon):
        self.program, self.dir, self.processes, self.mm = daemon, tempfile.mkdtemp(prefix="spacebar-"), {}, None
        for bus in "system", "session":
            with open(self.dir + "/" + bus + ".conf", "w") as f:
                f.write(BUS % (self.dir + "/" + bus))
            p = subprocess.Popen(["dbus-daemon", "--config-file", f.name, "--nofork", "--print-address=1"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
            p.stdout.readline()
            self.processes[bus] = p

    def service(self, slots=(1, 2), identifier="890010000000000000%d", **stored):
        self.mm = ModemManager("unix:path=" + self.dir + "/system", {int(k[3:]): v for k, v in stored.items()}, slots, identifier)
        self.mm.publish(*slots)

    def service_gone(self):
        self.mm.bus.close()

    def daemon(self):
        self.log = open(self.dir + "/daemon.log", "a")
        self.processes["daemon"] = subprocess.Popen([self.program], stdout=self.log, stderr=self.log, env={
            "PATH": os.environ["PATH"], "LANG": "C.UTF-8", "HOME": self.dir, "XDG_RUNTIME_DIR": self.dir, "QT_QPA_PLATFORM": "offscreen",
            "QT_FORCE_STDERR_LOGGING": "1", "DBUS_SYSTEM_BUS_ADDRESS": "unix:path=" + self.dir + "/system",
            "DBUS_SESSION_BUS_ADDRESS": "unix:path=" + self.dir + "/session"})

    def texts(self, column="text"):
        for root, _, files in os.walk(self.dir + "/.local/share"):
            for f in files:
                if f.endswith(".sqlite"):
                    database = sqlite3.connect("file:%s?mode=ro" % os.path.join(root, f), uri=True)
                    try:
                        return sorted(r[0] or "" for r in database.execute("SELECT %s FROM Messages" % column))
                    except sqlite3.Error:
                        return []
                    finally:
                        database.close()
        return []

    def expect(self, *texts, seconds=8, column="text"):
        end = time.monotonic() + seconds
        while self.texts(column) != sorted(texts):
            if self.processes["daemon"].poll() is not None:
                return "the daemon ended (%s)" % self.processes["daemon"].returncode
            if time.monotonic() > end:
                return "messages: %s, expected %s" % (self.texts(column), sorted(texts))
            pause(0.05)
        pause(0.5)
        return None if self.texts(column) == sorted(texts) else "messages: %s, expected %s" % (self.texts(column), sorted(texts))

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


def again(b, *slots):
    b.service_gone()
    pause(0.5)
    b.service(slots or (1, 2))
    pause(0.5)


def both_sims_modemmanager_away(b):
    """ModemManager starts anew, with the same paths, and the messages came meanwhile."""
    b.service()
    b.daemon()
    pause(1.5)
    again(b)
    b.mm.receive(1, "one")
    b.mm.receive(2, "two")
    return b.expect("one", "two") or (b.mm.left() and "left on the modem") or None


def not_deleted(b):
    """ModemManager ends before the modem has deleted the message, which comes again; twice, and one with the same text is another."""
    b.service()
    b.daemon()
    pause(1.5)
    b.mm.keeps = True
    b.mm.receive(1, "one", 1)
    error = b.expect("one")
    again(b)
    b.mm.keeps = True
    b.mm.receive(1, "one", 1)
    error = error or b.expect("one")
    again(b)
    b.mm.receive(1, "one", 1)
    b.mm.receive(1, "one", 2)
    return error or b.expect("one", "one") or (b.mm.left() and "left on the modem") or None


def deleted(b):
    """The modem confirms that it deleted the message, and has it all the same when ModemManager starts anew. The paths of
    messages start anew as well, and that of a sent message on the other SIM, which stays, is used again."""
    b.service()
    b.daemon()
    pause(1.5)
    b.mm.receive(1, "sent", state=5)
    b.mm.receive(2, "one", 1)
    error = b.expect("one") or (b.mm.left() != 1 and "not deleted") or None
    for first, second in (2, 1), (1, 2):
        again(b, first)
        if first == 2:
            b.mm.receive(2, "one", 1)
            pause(1)
        b.mm.publish(second)
        pause(0.5)
        if first == 1:
            b.mm.receive(2, "one", 1)
        error = error or b.expect("one") or (b.mm.left() and "left on the modem") or None
    return error


def sim_after_restart(b):
    """A message that comes while only its modem is there again, and later ones, have their own SIM."""
    b.service()
    b.daemon()
    pause(1.5)
    b.mm.receive(1, "sent", state=5)
    pause(0.3)
    again(b, 2)
    b.mm.receive(2, "one")
    pause(0.5)
    b.mm.publish(1)
    pause(0.5)
    b.mm.receive(1, "two")
    b.mm.receive(2, "three")
    error = b.expect("one/2", "two/1", "three/2", column="text || '/' || substr(sim, -1)")
    return error or (b.mm.left() and "left on the modem") or None


def sim_not_read(b):
    """The SIM has no identifier after the restart: the message is the same."""
    b.service()
    b.daemon()
    pause(1.5)
    b.mm.receive(1, "one", 1)
    error = b.expect("one")
    b.service_gone()
    pause(0.5)
    b.service(identifier="")
    pause(0.5)
    b.mm.receive(1, "one", 1)
    b.mm.receive(1, "one", 2)
    return error or b.expect("one", "one") or (b.mm.left() and "left on the modem") or None


def others(b):
    """Messages that are alike and not the same: another time, another SIM, no time or none that can be read."""
    b.service()
    b.daemon()
    pause(1.5)
    sent = []
    for slot, time_sent in (1, 1), (1, 2), (2, 1), (1, ""), (1, ""), (1, "unknown"), (1, "unknown"):
        b.mm.receive(slot, "one", time_sent)
        sent.append("one")
    return b.expect(*sent) or (b.mm.left() and "left on the modem") or None


def mms(b):
    """Two notifications of an MMS in the same second are two messages, and each of them stays one."""
    def notification(n):
        return b"\x01\x06\x03\xbe\xaf\x84\x8c\x82\x98t%d\0\x8d\x90\x83http://mms.invalid/%d\0" % (n, n)

    both = ["http://mms.invalid/1", "http://mms.invalid/2"]
    b.service()
    b.daemon()
    pause(1.5)
    for n in 1, 2:
        b.mm.receive(1, notification(n), 1)
    error = b.expect(*both, seconds=15, column="contentLocation")      # without mobile data the daemon waits 10 s
    again(b)
    for n in 1, 2:
        b.mm.receive(1, notification(n), 1)
    pause(10)
    return error or b.expect(*both, column="contentLocation") or (b.mm.left() and "left on the modem") or None


def in_parts(b):
    """State, text and time change together when the last part is there."""
    b.service()
    b.daemon()
    pause(1.5)
    b.mm.keeps = True
    sms = b.mm.receive(1, "", 1, state=2)
    pause(0.3)
    b.mm.objects[ROOT + "/Modem/1"].connected()     # the daemon looks at all messages then
    pause(0.3)
    new = {"State": dbus.UInt32(3), "Text": "one", "Timestamp": "2026-01-01T12:00:02+01:00"}
    sms.interfaces[SMS].update(new)
    sms.PropertiesChanged(SMS, new, [])
    error = b.expect("one")
    again(b)
    b.mm.receive(1, "one", 2)
    return error or b.expect("one")


SCENARIOS = {f.__name__: f for f in (both_sims, both_sims_modemmanager_away, not_deleted, deleted, sim_after_restart, sim_not_read, others, mms, in_parts)}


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
