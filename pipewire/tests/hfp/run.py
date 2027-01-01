#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Dialling from a car or headset: the HFP audio gateway of PipeWire against a simulated ModemManager.

usage: run.py <SPA plugin directory> [-v] [-j N] [--modem-daemon <file>] [scenario...]

The plugin directory is the one that contains bluez5/libspa-bluez5.so, e.g. build/spa/plugins. Every scenario starts
pipewire with the Bluetooth monitor on private buses, with a simulated BlueZ that hands it the connection of a
hands-free device. The test is that device: it sends AT commands and reads the answers. Nothing of the real system is
used: no Bluetooth, no modem, no sound. All numbers are invented or go to the simulated modem only.

ModemManager is the simulated one of ../../../plasma-dialer/tests/calls/run.py. With --modem-daemon the modem daemon of
Plasma Dialer runs next to PipeWire in every scenario; it has to work with any version, as the packages are updated one
by one.

Needs python3-dbus, python3-gi, dbus-daemon, pipewire-bin and libpipewire-0.3-modules.
"""

import argparse
import concurrent.futures
import importlib.util
import os
import socket
import sys

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("calls", os.path.join(HERE, "../../../plasma-dialer/tests/calls/run.py"))
calls = importlib.util.module_from_spec(spec)
sys.modules["calls"] = calls
spec.loader.exec_module(calls)
from calls import A, ACTIVE, DIALING, IN, OUT, RINGING_OUT, TERMINATED, UNKNOWN, ModemManager, Refused  # noqa: E402

EMERGENCY = "112"       # only ever for the simulated modem
ADAPTER, DEVICE = "/org/bluez/hci0", "/org/bluez/hci0/dev_02_00_00_00_00_02"
HANDS_FREE = "0000111e-0000-1000-8000-00805f9b34fb"
AUDIO_GATEWAY = "0000111f-0000-1000-8000-00805f9b34fb"

PIPEWIRE = """
context.properties = { support.dbus = true  core.daemon = true  core.name = hfp-test  log.level = 2 }
context.spa-libs = { support.* = support/libspa-support  api.bluez5.* = bluez5/libspa-bluez5 }
context.modules = [
    { name = libpipewire-module-protocol-native }
    { name = libpipewire-module-spa-device-factory }
]
context.objects = [
    { factory = spa-device-factory
      args = { factory.name = api.bluez5.enum.dbus
               bluez5.roles = [ hfp_ag ]
               bluez5.hfphsp-backend-native-modem = "any" } }
]
"""


class Call(calls.Call):
    """Start as the test wants it."""

    @dbus.service.method(calls.CALL, async_callbacks=("done", "failed"))
    def Start(self, done, failed):
        test = self.mm.test
        if test.start == "denied" or self.state != UNKNOWN or test.no_service:
            test.starts.append(self.number)
            self.mm.log("Start %s, state %d" % (self.path[-6:], self.state))
            if self.state == UNKNOWN and test.no_service:
                # as for a modem without a SIM card, which may place emergency calls only
                self.change(TERMINATED)
            failed(Refused("no"))
            return
        test.starts.append(self.number)
        self.change(DIALING)
        if test.start == "slow":        # the modem is busy with it for as long as the network takes
            test.started = done, failed
        else:
            done()


class Modem(calls.Modem):
    @dbus.service.method(calls.VOICE, "a{sv}", "o")
    def CreateCall(self, properties):
        if self.mm.test.no_call:
            raise Refused("no call")
        call = Call(self.mm, str(properties["number"]), OUT, UNKNOWN)
        if self.mm.test.other_starts:
            # a program that starts every new call, and is faster: before or after this reply
            if self.mm.test.other_starts == "before":
                call.change(DIALING)
            else:
                GLib.idle_add(call.change, DIALING, priority=GLib.PRIORITY_HIGH)
        return dbus.ObjectPath(call.path)


calls.Call, calls.Modem = Call, Modem


class Bluez(dbus.service.Object):
    """The parts of BlueZ that hand over the connection of one hands-free device."""

    def __init__(self, test, bus):
        self.test, self.bus, self.profile = test, bus, None
        super().__init__(bus, "/")
        self.manager = ProfileManager(self)
        self.name = dbus.service.BusName("org.bluez", bus)

    @dbus.service.method(calls.OBJECTS, "", "a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        uuids = dbus.Array([HANDS_FREE], signature="s")
        return {dbus.ObjectPath("/org/bluez"): {"org.bluez.ProfileManager1": dbus.Dictionary({}, signature="sv")},
                dbus.ObjectPath(ADAPTER): {"org.bluez.Adapter1": {
                    "Address": "02:00:00:00:00:01", "Name": "phone", "Alias": "phone", "Class": dbus.UInt32(0),
                    "Powered": True, "UUIDs": dbus.Array([AUDIO_GATEWAY], signature="s")}},
                dbus.ObjectPath(DEVICE): {"org.bluez.Device1": {
                    "Address": "02:00:00:00:00:02", "Name": "car", "Alias": "car", "Adapter": dbus.ObjectPath(ADAPTER),
                    "Paired": True, "Trusted": True, "Connected": True, "ServicesResolved": True, "UUIDs": uuids}}}


class ProfileManager(dbus.service.Object):
    def __init__(self, bluez):
        self.bluez = bluez
        super().__init__(bluez.bus, "/org/bluez")

    @dbus.service.method("org.bluez.ProfileManager1", "osa{sv}", sender_keyword="sender")
    def RegisterProfile(self, path, uuid, options, sender):
        if uuid == AUDIO_GATEWAY:
            self.bluez.profile = sender, path


class Test(calls.Test):
    def __init__(self, plugins, name, verbose, modem_daemon):
        super().__init__(plugins, name, verbose)
        self.start, self.started, self.other_starts, self.no_call = "normal", None, None, False
        self.modem_daemon, self.received, self.hands_free = modem_daemon, [], None

    def steps(self, scenario):
        for bus in "system", "session":
            with open(self.path(bus + ".conf"), "w") as config:
                config.write(calls.BUS % self.path(bus))
            self.spawn("dbus-" + bus, "dbus-daemon", "--nofork", "--config-file=" + self.path(bus + ".conf"))
        yield lambda: os.path.exists(self.path("system")) and os.path.exists(self.path("session"))
        self.session = dbus.bus.BusConnection("unix:path=" + self.path("session"))
        self.bluez = Bluez(self, dbus.bus.BusConnection("unix:path=" + self.path("system")))
        self.mm = ModemManager(self)
        if self.modem_daemon:
            self.spawn("modem-daemon", self.modem_daemon)
            yield lambda: self.session.name_has_owner("org.kde.telephony.CallUtils")
            yield 0.3
        with open(self.path("pipewire.conf"), "w") as config:
            config.write(PIPEWIRE)
        self.spawn("pipewire", "env", "SPA_PLUGIN_DIR=" + self.build, "PIPEWIRE_DEBUG=2,spa.bluez5*:4",
                   "pipewire", "-c", self.path("pipewire.conf"))
        yield lambda: self.bluez.profile
        yield 0.3
        self.connect()
        yield from self.command("AT+BRSF=%d" % (1 << 1 | 1 << 2 | 1 << 5))
        for text in "AT+CIND=?", "AT+CIND?", "AT+CMER=3,0,0,1", "AT+CHLD=?", "AT+CMEE=1", "AT+CLIP=1":
            yield from self.command(text)
        yield 0.1
        self.received.clear()
        yield from scenario(self)
        self.expect("pipewire runs", self.processes["pipewire"].poll(), None)
        self.expect("running calls deleted", self.deleted_running, [])

    def connect(self):
        self.hands_free, phone = socket.socketpair()
        self.hands_free.setblocking(False)
        GLib.io_add_watch(self.hands_free, GLib.IO_IN | GLib.IO_HUP, self.receive)
        sender, path = self.bluez.profile
        self.bluez.bus.call_async(sender, path, "org.bluez.Profile1", "NewConnection", "oha{sv}",
                                  (dbus.ObjectPath(DEVICE), dbus.types.UnixFd(phone), {}), lambda *a: None,
                                  lambda e: self.problems.append("NewConnection: %s" % e))
        phone.close()

    def receive(self, source, condition):
        try:
            data = self.hands_free.recv(4096)
        except OSError:
            data = b""
        for line in data.decode().replace("\n", "\r").split("\r"):
            if line:
                self.log("< " + line)
                self.received.append(line)
        return bool(data)

    def send(self, text):
        self.log("> " + text)
        self.received.clear()
        self.hands_free.send(text.encode() + b"\r")

    def answer(self):
        return next((line for line in self.received if line in ("OK", "ERROR") or line.startswith("+CME ERROR")), None)

    def command(self, text):
        self.send(text)
        yield self.answer

    def states(self, number=A):
        return [c.state for c in self.mm.calls.values() if c.number == number]


# --- scenarios ---

def dial(t):
    """ATD places the call, once. The answer comes before the indicator of the call."""
    yield from t.command("ATD%s;" % A)
    yield 0.3
    t.expect("started", t.starts, [A])
    t.expect("received", t.received, ["OK", "+CIEV: 3,2"])
    t.mm.call().change(RINGING_OUT)
    t.mm.call().change(ACTIVE)
    yield 0.2
    t.expect("received", t.received[2:], ["+CIEV: 3,3", "+CIEV: 2,1", "+CIEV: 3,0"])
    yield from t.command("AT+CHUP")
    t.expect("hung up", t.answer(), "OK")


def dial_emergency(t):
    yield from t.command("ATD%s;" % EMERGENCY)
    yield 0.3
    t.expect("answer", t.answer(), "OK")
    t.expect("started", t.starts, [EMERGENCY])
    t.expect("state", t.states(EMERGENCY), [DIALING])


def redial(t):
    """AT+BLDN places a call to the number dialled last."""
    yield from t.command("ATD%s;" % A)
    t.mm.call().change(ACTIVE)
    yield 0.2
    yield from t.command("AT+CHUP")
    yield 0.2
    yield from t.command("AT+BLDN")
    yield 0.3
    t.expect("answer", t.answer(), "OK")
    t.expect("started", t.starts, [A, A])


def slow_network(t):
    """The modem is done with Start late. The answer does not wait for it, so the call can be hung up meanwhile."""
    t.start = "slow"
    yield from t.command("ATD%s;" % A)
    t.expect("answer", t.answer(), "OK")
    yield 0.2
    yield from t.command("AT+CHUP")
    t.expect("hung up", t.answer(), "OK")
    t.started[1](Refused("cancelled"))
    yield 0.3
    t.expect("answers", [line for line in t.received if "CIEV" not in line], ["OK"])
    t.expect("started", t.starts, [A])


def no_network(t):
    """The modem is not registered in a network: ModemManager decides about the call, as for one dialled at the phone."""
    t.mm.modem.PropertiesChanged(calls.MODEM, {"State": dbus.Int32(7)}, [])     # searching
    yield 0.2
    t.expect("indicator of the network", t.received, ["+CIEV: 1,0"])
    for number, text in enumerate(("ATD%s;" % A, "AT+BLDN"), 1):
        yield from t.command(text)
        t.expect("answer to " + text[:7], t.answer(), "OK")
        t.expect("started", t.starts, [A] * number)
        yield 0.2
        yield from t.command("AT+CHUP")
        t.expect("hung up", t.answer(), "OK")
        yield 0.2
    t.no_service = True
    yield from t.command("ATD%s;" % A)
    t.expect("answer when ModemManager refuses", t.answer(), "+CME ERROR: 0")


def refused(t):
    """ModemManager does not place the call, e.g. for lack of a SIM card: the device shows the error."""
    t.no_service = True
    yield from t.command("ATD%s;" % A)
    yield 0.3
    t.expect("received", t.received, ["+CME ERROR: 0"])
    t.expect("started", t.starts, [A])
    t.no_service = False
    yield from t.command("ATD%s;" % A)
    t.expect("answer to the next one", t.answer(), "OK")


def no_call(t):
    """CreateCall fails."""
    t.no_call = True
    yield from t.command("ATD%s;" % A)
    yield 0.3
    t.expect("received", t.received, ["+CME ERROR: 0"])
    t.expect("started", t.starts, [])


def not_started(t):
    """Start fails before ModemManager looked at the call: it does not stay behind."""
    t.start = "denied"
    yield from t.command("ATD%s;" % A)
    yield 0.3
    t.expect("received", t.received, ["+CME ERROR: 0"])
    t.expect("calls left", t.states(), [])
    t.deleted_running.clear()       # this one did not run


def other_starts(t, when="after"):
    """Another program starts every new call, as Plasma Dialer did: one call, and no error for the second start."""
    t.other_starts = when
    yield from t.command("ATD%s;" % A)
    yield 0.3
    # as long as ModemManager has not told which call is the one of the command, the indicator goes first
    t.expect("received", t.received if when == "after" else sorted(t.received, reverse=True), ["OK", "+CIEV: 3,2"])
    t.expect("state", t.states(), [DIALING])


def other_starts_first(t):
    yield from other_starts(t, "before")


def service_lost(t):
    """ModemManager disappears before it answers."""
    t.start = "slow"
    yield from t.command("ATD%s;" % A)
    t.mm.crash()
    yield 0.4
    t.expect("received", t.received, ["OK", "+CIEV: 3,2", "+CIEV: 3,0", "+CIEV: 1,0"])
    yield from t.command("ATD%s;" % A)
    t.expect("answer without ModemManager", t.answer(), "+CME ERROR: 1")


def device_lost(t):
    """The connection of the device ends while the call is placed: the call goes on at the phone."""
    t.start = "slow"
    yield from t.command("ATD%s;" % A)
    t.hands_free.close()
    yield 0.2
    t.started[0]()
    yield 0.3
    t.expect("state", t.states(), [DIALING])


SCENARIOS = [dial, dial_emergency, redial, slow_network, no_network, refused, no_call, not_started, other_starts, other_starts_first, service_lost,
             device_lost]


def one(plugins, scenario, verbose, modem_daemon):
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    test = Test(plugins, scenario.__name__, verbose, modem_daemon)
    test.run(scenario)
    return scenario.__name__, test.problems, test.lines


def main():
    names = {scenario.__name__: scenario for scenario in SCENARIOS}
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("plugins")
    parser.add_argument("-v", action="store_true", help="show the events")
    parser.add_argument("-j", type=int, default=6)
    parser.add_argument("--modem-daemon", help="modem-daemon of Plasma Dialer, to run next to PipeWire")
    parser.add_argument("scenario", nargs="*", metavar="scenario", help=", ".join(names))
    args = parser.parse_args()
    unknown = [name for name in args.scenario if name not in names]
    if unknown:
        parser.error("no such scenario: " + " ".join(unknown))
    chosen = [names[name] for name in args.scenario] or SCENARIOS
    failed = 0
    with concurrent.futures.ProcessPoolExecutor(args.j, max_tasks_per_child=1) as pool:
        for future in [pool.submit(one, os.path.abspath(args.plugins), scenario, args.v, args.modem_daemon) for scenario in chosen]:
            name, problems, lines = future.result()
            print("%-16s %s" % (name, "FAIL" if problems else "ok"))
            for problem in problems:
                print("    " + problem)
            if args.v:
                print("\n".join("    " + line for line in lines))
            failed += bool(problems)
    print("%d of %d ok" % (len(chosen) - failed, len(chosen)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
