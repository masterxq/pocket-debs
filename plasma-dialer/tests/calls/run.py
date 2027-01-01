#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Call tests for the two daemons of Plasma Dialer against a simulated ModemManager.

usage: run.py <build directory of plasma-dialer> [-v] [-j N] [scenario...]

Every scenario starts modem-daemon and kde-telephony-daemon on two private buses with an empty data directory, and
checks which calls ModemManager was told to start and what the list of calls contains in the end. Nothing of the real
session is used: no modem, no sound, no window. All numbers are invented.

The simulated ModemManager follows the real one: Start is refused for a call that is not in the state unknown, a
terminated call stays terminated, a call that was set up before ModemManager started is published as active or held,
and the paths of calls count from 0 after each start. "double_end" breaks the second rule on purpose.

Needs python3-dbus, python3-gi, dbus-daemon and the client configuration of PipeWire (pipewire-bin). The build directory
needs the targets modem-daemon and kde-telephony-daemon only.
"""

import argparse
import concurrent.futures
import os
import shutil
import signal
import socket
import sqlite3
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
MODEM, VOICE, CALL = MM + ".Modem", MM + ".Modem.Voice", MM + ".Call"
PROPERTIES, OBJECTS = "org.freedesktop.DBus.Properties", "org.freedesktop.DBus.ObjectManager"
NOTES = "org.freedesktop.Notifications"
UNKNOWN, DIALING, RINGING_OUT, RINGING_IN, ACTIVE, HELD, WAITING, TERMINATED = range(8)
IN, OUT = 1, 2
A, B = "+4930123401", "+4930123402"     # invented
EMERGENCY = "112"       # only ever for the simulated modem

BUS = """<busconfig><listen>unix:path=%s</listen><auth>EXTERNAL</auth><policy context="default"><allow send_destination="*"/>
<allow receive_sender="*"/><allow own="*"/></policy></busconfig>"""


class Refused(dbus.DBusException):
    _dbus_error_name = MM + ".Error.Core.Failed"


class Properties(dbus.service.Object):
    @dbus.service.method(PROPERTIES, "s", "a{sv}")
    def GetAll(self, interface):
        return self.properties().get(interface, {})

    @dbus.service.method(PROPERTIES, "ss", "v")
    def Get(self, interface, name):
        return self.properties()[interface][name]

    @dbus.service.signal(PROPERTIES, "sa{sv}as")
    def PropertiesChanged(self, interface, changed, invalidated):
        pass


class Call(Properties):
    def __init__(self, mm, number, direction, state):
        self.mm, self.number, self.direction, self.state = mm, number, direction, state
        self.path = "%s/Call/%d" % (ROOT, mm.count)
        mm.count += 1
        super().__init__(mm.bus, self.path)
        mm.calls[self.path] = self
        mm.modem.CallAdded(self.path)

    def properties(self):
        return {CALL: {"State": dbus.Int32(self.state), "StateReason": dbus.Int32(0), "Direction": dbus.Int32(self.direction),
                       "Number": self.number, "Multiparty": False, "AudioPort": "",
                       "AudioFormat": dbus.Dictionary({}, signature="sv")}}

    @dbus.service.signal(CALL, "iiu")
    def StateChanged(self, old, new, reason):
        pass

    def change(self, state):
        if state == self.state or self.state == TERMINATED:
            return
        old, self.state = self.state, state
        self.mm.log("%s %d -> %d" % (self.path[-6:], old, state))
        self.PropertiesChanged(CALL, {"State": dbus.Int32(state)}, [])
        self.StateChanged(old, state, 0)

    @dbus.service.method(CALL, async_callbacks=("done", "failed"))
    def Start(self, done, failed):
        test = self.mm.test
        self.mm.log("Start " + self.path[-6:])
        test.starts.append(self.number)
        if self.state != UNKNOWN:
            failed(Refused("This call was not in unknown state, cannot start it"))
        elif test.start == "denied":
            failed(Refused("not allowed"))
        else:
            self.change(DIALING)
            if test.no_service:
                self.change(TERMINATED)
                failed(Refused("no service"))
            elif test.start == "slow":      # the modem is busy with it for as long as the network takes
                test.started = done, failed
            else:
                done()

    @dbus.service.method(CALL)
    def Accept(self):
        self.change(ACTIVE)

    @dbus.service.method(CALL)
    def Hangup(self):
        self.change(TERMINATED)


class Modem(Properties):
    PATH = ROOT + "/Modem/0"

    def __init__(self, mm):
        self.mm = mm
        super().__init__(mm.bus, self.PATH)

    def properties(self):
        interfaces = {MODEM: {"State": dbus.Int32(8), "Device": "/simulated", "PrimaryPort": "x", "Sim": dbus.ObjectPath("/")},
                      MODEM + ".Modem3gpp": {"RegistrationState": dbus.UInt32(1)}}
        if self.mm.test.voice:
            interfaces[VOICE] = {"Calls": dbus.Array(list(self.mm.calls), signature="o"), "EmergencyOnly": False}
        return interfaces

    @dbus.service.signal(VOICE, "o")
    def CallAdded(self, path):
        pass

    @dbus.service.signal(VOICE, "o")
    def CallDeleted(self, path):
        pass

    @dbus.service.method(VOICE, "a{sv}", "o", async_callbacks=("done", "failed"))
    def CreateCall(self, properties, done, failed):
        if not self.mm.test.voice:
            failed(dbus.DBusException("no such interface", name="org.freedesktop.DBus.Error.UnknownMethod"))
        elif self.mm.test.create == "refused":
            failed(Refused("no call"))
        elif self.mm.test.create != "hangs":
            done(dbus.ObjectPath(Call(self.mm, str(properties["number"]), OUT, UNKNOWN).path))

    @dbus.service.method(VOICE, "o")
    def DeleteCall(self, path):
        self.mm.log("DeleteCall " + path[-6:])
        if self.mm.test.keeps_calls:
            return
        if path not in self.mm.calls:
            raise Refused("no such call")
        call = self.mm.calls.pop(path)
        if call.state != TERMINATED:
            self.mm.test.deleted_running.append(call.number)
        call.remove_from_connection()
        self.CallDeleted(path)


class Root(dbus.service.Object):
    def __init__(self, mm):
        self.mm = mm
        super().__init__(mm.bus, ROOT)

    @dbus.service.method(OBJECTS, "", "a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        return dbus.Dictionary({dbus.ObjectPath(Modem.PATH): self.mm.modem.properties()} if self.mm.modem else {},
                               signature="oa{sa{sv}}")

    @dbus.service.signal(OBJECTS, "oa{sa{sv}}")
    def InterfacesAdded(self, path, interfaces):
        pass

    @dbus.service.signal(OBJECTS, "oas")
    def InterfacesRemoved(self, path, interfaces):
        pass


class ModemManager:
    """One run of the service. The calls given exist before the modem is published, like those it finds on the modem."""

    def __init__(self, test, *calls):
        self.test, self.calls, self.count, self.modem = test, {}, 0, None
        self.bus = dbus.bus.BusConnection("unix:path=" + test.path("system"))
        self.root = Root(self)
        self.name = dbus.service.BusName(MM, self.bus)
        self.modem = Modem(self)
        for call in calls:
            Call(self, *call)
        self.root.InterfacesAdded(Modem.PATH, self.modem.properties())

    def log(self, text):
        self.test.log("MM " + text)

    def call(self, number=A):
        return [c for c in self.calls.values() if c.number == number][-1]

    def lose_modem(self):
        self.root.InterfacesRemoved(Modem.PATH, [MODEM, MODEM + ".Modem3gpp", VOICE])
        self.modem.remove_from_connection()
        self.modem = None

    def crash(self):
        self.log("gone")
        self.bus.close()


class Notifications(dbus.service.Object):
    def __init__(self, test, bus):
        self.test, self.count = test, 0
        super().__init__(bus, "/org/freedesktop/Notifications")

    @dbus.service.method(NOTES, "susssasa{sv}i", "u")
    def Notify(self, app, replaces, icon, title, text, actions, hints, timeout):
        self.count += 1
        self.test.log("notification: " + title)
        self.test.notes.append(str(title))
        self.test.texts.append(str(text))
        return dbus.UInt32(int(replaces) or self.count)

    @dbus.service.method(NOTES, "u")
    def CloseNotification(self, number):
        self.NotificationClosed(number, 3)

    @dbus.service.method(NOTES, "", "as")
    def GetCapabilities(self):
        return ["actions", "body", "body-markup", "persistence"]

    @dbus.service.method(NOTES, "", "ssss")
    def GetServerInformation(self):
        return "test", "test", "1", "1.2"

    @dbus.service.signal(NOTES, "uu")
    def NotificationClosed(self, number, reason):
        pass


class Test:
    def __init__(self, build, name, verbose):
        self.build, self.name, self.verbose = build, name, verbose
        self.dir, self.begin, self.processes = tempfile.mkdtemp(prefix="dialer-calls-"), time.monotonic(), {}
        self.starts, self.deleted_running, self.notes, self.problems, self.lines = [], [], [], [], []
        self.texts, self.failures = [], []
        self.no_service = self.keeps_calls = False
        self.voice, self.create, self.start, self.started = True, "normal", "normal", None
        self.mm = None

    def path(self, name):
        return os.path.join(self.dir, name)

    def log(self, text):
        self.lines.append("%6.2f %s" % (time.monotonic() - self.begin, text))

    def listens(self, bus):
        """The file of the socket is there a moment before."""
        with socket.socket(socket.AF_UNIX) as s:
            return s.connect_ex(self.path(bus)) == 0

    def spawn(self, name, *command):
        env = {"PATH": os.environ["PATH"], "LANG": "C.UTF-8", "HOME": self.dir, "XDG_RUNTIME_DIR": self.dir,
               "QT_QPA_PLATFORM": "offscreen", "QT_FORCE_STDERR_LOGGING": "1",
               "DBUS_SYSTEM_BUS_ADDRESS": "unix:path=" + self.path("system"),
               "DBUS_SESSION_BUS_ADDRESS": "unix:path=" + self.path("session")}
        if "LD_LIBRARY_PATH" in os.environ:
            env["LD_LIBRARY_PATH"] = os.environ["LD_LIBRARY_PATH"]
        with open(self.path(name + ".log"), "a") as out:
            self.processes[name] = subprocess.Popen(command, env=env, stdout=out, stderr=out)

    def daemon(self, name):
        """Starts a daemon and waits until it can be used."""
        self.spawn(name, os.path.join(self.build, "bin", name))
        service = {"modem-daemon": "org.kde.telephony.CallUtils", "kde-telephony-daemon": "org.kde.telephony.DialerUtils"}[name]
        yield lambda: self.session.name_has_owner(service)

    def kill(self, name):
        process = self.processes.pop(name)
        process.kill()
        process.wait()
        self.log(name + " killed")

    def app(self, method, *args):
        """What the call screen asks the modem daemon for."""
        self.session.call_async("org.kde.telephony.CallUtils", "/org/kde/telephony/CallUtils/tel/mm", "org.kde.telephony.CallUtils",
                                method, "s" * len(args), args, lambda *a: None, lambda e: self.problems.append("%s: %s" % (method, e)))

    def dial(self, number=A):
        self.app("dial", Modem.PATH, number)
        yield lambda: any(c.number == number and c.state == DIALING for c in self.mm.calls.values())
        yield 0.2

    def talk(self, number=A, seconds=1.4):
        """A call placed here and answered. The time of a call counts in whole seconds."""
        yield from self.dial(number)
        self.mm.call(number).change(RINGING_OUT)
        self.mm.call(number).change(ACTIVE)
        yield seconds

    def restart(self, *calls, seconds=1.0):
        """ModemManager crashes and comes back with the calls that go on."""
        self.mm.crash()
        yield seconds
        self.mm = ModemManager(self, *calls)
        yield 0.8

    def rows(self):
        database = sqlite3.connect("file:%s?mode=ro" % self.path(".local/share/plasma-dialer/calls.sqlite"), uri=True)
        try:
            return database.execute("SELECT communicationWith, direction, duration, state FROM History ORDER BY id").fetchall()
        finally:
            database.close()

    def expect(self, what, value, wanted):
        if value != wanted:
            self.problems.append("%s: %s, expected %s" % (what, value, wanted))

    def expect_rows(self, *wanted):
        """(number, direction, shortest duration, 0 for a call that was not answered)"""
        rows = self.rows()
        self.log("list of calls: %s" % rows)
        good = len(rows) == len(wanted) and all(
            row[:2] == (number, direction) and row[3] == TERMINATED and (row[2] >= shortest if shortest else row[2] == 0)
            for row, (number, direction, shortest) in zip(rows, wanted))
        if not good:
            self.problems.append("list of calls: %s, expected %s" % (rows, list(wanted)))

    def steps(self, scenario):
        # without it no notification is sent
        events = os.path.join(self.build, "plasma-dialer/src/plasma-dialer.notifyrc")
        os.makedirs(self.path(".local/share/knotifications6"))
        shutil.copy(events, self.path(".local/share/knotifications6"))
        for bus in "system", "session":
            with open(self.path(bus + ".conf"), "w") as config:
                config.write(BUS % self.path(bus))
            self.spawn("dbus-" + bus, "dbus-daemon", "--nofork", "--config-file=" + self.path(bus + ".conf"))
        yield lambda: self.listens("system") and self.listens("session")
        self.session = dbus.bus.BusConnection("unix:path=" + self.path("session"))
        self.notifications = Notifications(self, self.session)
        self.notifications_name = dbus.service.BusName(NOTES, self.session)
        self.session.add_signal_receiver(lambda number, reason: self.failures.append((str(number), str(reason))), "dialFailed",
                                         "org.kde.telephony.CallUtils")
        yield from self.daemon("kde-telephony-daemon")
        yield from scenario(self)
        for name in "modem-daemon", "kde-telephony-daemon":
            if name in self.processes:
                self.expect(name + " runs", self.processes[name].poll(), None)
        self.expect("running calls deleted", self.deleted_running, [])
        for name in "modem-daemon", "kde-telephony-daemon":
            if os.path.exists(self.path(name + ".log")):
                with open(self.path(name + ".log"), errors="replace") as log:
                    self.expect("numbers in the log of " + name, [line for line in log if A[3:] in line or B[3:] in line], [])

    def expect_failure(self, *wanted):
        """(number, reason): what the daemon says, and what the user sees while the dialer is not in front"""
        self.expect("not dialed", self.failures, list(wanted))
        self.expect("notifications about it", self.notes.count("Call not possible"), len(wanted))

    def run(self, scenario):
        loop, steps, state = GLib.MainLoop(), self.steps(scenario), {"until": None, "limit": 0}

        def tick():
            now = time.monotonic()
            until = state["until"]
            try:
                if callable(until):
                    if not until():
                        if now < state["limit"]:
                            return True
                        raise TimeoutError("nothing happened for 8 s")
                elif until and now < until:
                    return True
                step = next(steps)
                state.update(until=step if callable(step) else now + step, limit=now + 8)
                return True
            except StopIteration:
                pass
            except Exception as error:
                self.problems.append("%s: %s" % (type(error).__name__, error))
            loop.quit()
            return False

        GLib.timeout_add(20, tick)
        try:
            loop.run()
        finally:
            for process in reversed(self.processes.values()):
                process.send_signal(signal.SIGKILL)
                process.wait()
            if self.verbose:
                for name in "modem-daemon", "kde-telephony-daemon":
                    if os.path.exists(self.path(name + ".log")):
                        with open(self.path(name + ".log"), errors="replace") as log:
                            self.lines += ["  %s: %s" % (name, line.rstrip()) for line in log]
            shutil.rmtree(self.dir, ignore_errors=True)


# --- scenarios ---

def begin(t, *calls):
    t.mm = ModemManager(t, *calls)
    yield from t.daemon("modem-daemon")
    yield 0.3


def end(t, number=A):
    t.mm.call(number).change(TERMINATED)
    yield 0.4


def dial_answered(t):
    """The normal outgoing call."""
    yield from begin(t)
    yield from t.talk()
    yield from end(t)
    t.expect("started", t.starts, [A])
    t.expect_rows((A, OUT, 1))


def dial_twice(t):
    """Again within a second: two calls."""
    yield from begin(t)
    for number in A, A:
        yield from t.dial(number)
        yield from end(t, number)
    t.expect("started", t.starts, [A, A])
    t.expect_rows((A, OUT, 0), (A, OUT, 0))


def dial_refused(t):
    """ModemManager cannot place the call."""
    yield from begin(t)
    t.no_service = True
    t.app("dial", Modem.PATH, A)
    yield 1.6
    t.expect("started", t.starts, [A])
    t.expect_rows((A, OUT, 0))
    t.expect_failure((A, "call"))


def dial_in_front(t):
    """The dialer is in front and tells it itself."""
    yield from begin(t)
    t.session.call_blocking("org.kde.telephony.DialerUtils", "/org/kde/telephony/DialerUtils/tel/mm",
                            "org.kde.telephony.DialerUtils", "setCallScreenShown", "b", (True,))
    t.no_service = True
    t.app("dial", Modem.PATH, A)
    yield 1.6
    t.expect("not dialed", t.failures, [(A, "call")])
    t.expect("notifications about it", t.notes.count("Call not possible"), 0)


def dial_without_service(t):
    """ModemManager restarts, as with an update, when the user dials. The next try works."""
    yield from begin(t)
    t.mm.crash()
    yield 0.3
    t.app("dial", Modem.PATH, EMERGENCY)
    yield 1.6
    t.expect_failure((EMERGENCY, "modem"))
    t.mm = ModemManager(t)
    yield 0.8
    yield from t.dial(EMERGENCY)
    t.expect("started", t.starts, [EMERGENCY])
    t.expect_failure((EMERGENCY, "modem"))


def dial_without_modem(t):
    """No modem: the dialer names none, or one that is gone."""
    yield from begin(t)
    t.mm.lose_modem()
    yield 0.3
    for path in "", Modem.PATH:
        t.app("dial", path, EMERGENCY)
        yield 1.6
    t.expect_failure((EMERGENCY, "modem"), (EMERGENCY, "modem"))


def dial_without_voice(t):
    """A modem that is not set up, as with a SIM card it can not use."""
    t.voice = False
    yield from begin(t)
    t.app("dial", Modem.PATH, EMERGENCY)
    yield 1.6
    t.expect_failure((EMERGENCY, "modem"))


def dial_no_call(t):
    yield from begin(t)
    t.create = "refused"
    t.app("dial", Modem.PATH, A)
    yield 1.6
    t.expect_failure((A, "modem"))


def dial_no_answer(t):
    """ModemManager hangs. A call that rings meanwhile is still announced."""
    yield from begin(t)
    t.create = "hangs"
    t.app("dial", Modem.PATH, A)
    yield 0.5
    Call(t.mm, B, IN, RINGING_IN)
    yield 0.5
    t.expect("ringing", t.notes.count("Incoming call"), 1)
    yield 10.5
    t.expect_failure((A, "modem"))


def dial_not_allowed(t):
    """Start fails before ModemManager looked at the call: it does not stay behind."""
    yield from begin(t)
    t.start = "denied"
    t.app("dial", Modem.PATH, A)
    yield 1.6
    t.expect_failure((A, "call"))
    t.expect("calls left", list(t.mm.calls), [])
    t.deleted_running.clear()       # this one did not run


def dial_hung_up(t):
    """The user hangs up while the modem still dials: nothing to tell."""
    yield from begin(t)
    t.start = "slow"
    yield from t.dial()
    t.app("hangUp", Modem.PATH, t.mm.call().path)
    yield 0.3
    t.started[1](Refused("cancelled"))
    yield 1.6
    t.expect_failure()
    t.expect_rows((A, OUT, 0))


def dial_busy_after_ringing(t):
    """It rang, then the other side rejected the call: that call was placed."""
    yield from begin(t)
    t.start = "slow"
    yield from t.dial()
    call = t.mm.call()
    call.change(RINGING_OUT)
    yield 0.3
    call.change(TERMINATED)
    t.started[1](Refused("busy"))
    yield 1.6
    t.expect_failure()


def lost_starting(t):
    """ModemManager disappears while the modem dials."""
    yield from begin(t)
    t.start = "slow"
    yield from t.dial()
    t.mm.crash()
    yield 1.6
    t.expect_failure((A, "modem"))
    t.expect_rows((A, OUT, 0))


def incoming_answered(t):
    yield from begin(t)
    Call(t.mm, A, IN, RINGING_IN)
    yield 0.3
    t.app("accept", "", t.mm.call().path)
    yield 1.4
    yield from end(t)
    t.expect_rows((A, IN, 1))
    t.expect("missed", t.notes.count("Missed call"), 0)


def incoming_missed(t):
    yield from begin(t)
    Call(t.mm, A, IN, RINGING_IN)
    yield 0.3
    yield from end(t)
    t.expect_rows((A, IN, 0))
    t.expect("missed", t.notes.count("Missed call"), 1)


def missed_twice(t):
    """The caller tries again right away: two calls."""
    yield from begin(t)
    for _ in range(2):
        Call(t.mm, A, IN, RINGING_IN)
        yield 1.1
        yield from end(t)
    t.expect_rows((A, IN, 0), (A, IN, 0))


def announced_again(t):
    """ModemManager announces the modem again during a call, as it does when the modem gets more interfaces."""
    yield from begin(t)
    yield from t.talk()
    more = MODEM + ".Modem3gpp"
    t.mm.root.InterfacesAdded(Modem.PATH, {more: t.mm.modem.properties()[more]})
    yield 0.4
    t.expect("list of calls during the call", t.rows(), [])
    yield from end(t)
    t.expect("started", t.starts, [A])
    t.expect_rows((A, OUT, 1))


def name_is_no_markup(t):
    yield from begin(t)
    Call(t.mm, "A & B <i>", IN, RINGING_IN)
    yield 0.3
    yield from end(t, "A & B <i>")
    t.expect("texts", t.texts, ["A &amp; B &lt;i&gt;"] * 2)


def both_ring(t):
    """A call rings on each SIM. The first one rings again when the second is over."""
    yield from begin(t)
    Call(t.mm, A, IN, RINGING_IN)
    yield 0.3
    Call(t.mm, B, IN, RINGING_IN)
    yield 0.3
    t.expect("ringing", t.texts, [A, B])
    yield from end(t, B)
    t.expect("ringing after the second", [text for note, text in zip(t.notes, t.texts) if note == "Incoming call"], [A, B, A])
    t.app("accept", "", t.mm.call(A).path)
    yield 1.4
    yield from end(t, A)
    t.expect_rows((B, IN, 0), (A, IN, 1))
    t.expect("missed", t.notes.count("Missed call"), 1)


def both_ring_reject(t):
    yield from begin(t)
    for number in A, B:
        Call(t.mm, number, IN, RINGING_IN)
        yield 0.3
    t.app("hangUp", "", t.mm.call(B).path)
    yield 0.5
    t.expect("ringing", t.texts, [A, B, A])
    t.app("hangUp", "", t.mm.call(A).path)
    yield 0.5
    t.expect("ringing after both", t.texts, [A, B, A])


def both_ring_accept(t):
    """No ringing into a call, only after it."""
    yield from begin(t)
    for number in A, B:
        Call(t.mm, number, IN, RINGING_IN)
        yield 0.3
    t.app("accept", "", t.mm.call(B).path)
    yield 0.4
    t.expect("ringing", t.notes.count("Incoming call"), 2)
    yield 1
    yield from end(t, B)
    t.expect("ringing after the call", t.notes.count("Incoming call"), 3)


def found_unknown_at_start(t):
    """The modem daemon starts and finds an outgoing call in the state unknown: nobody asked it to dial."""
    yield from begin(t, (A, OUT, UNKNOWN))
    yield 0.5
    t.expect("started", t.starts, [])


def found_unknown_after_restart(t):
    """The same after a restart of ModemManager, under the path of a call that was dialled here before."""
    yield from begin(t)
    yield from t.talk()
    yield from t.restart((A, OUT, UNKNOWN))
    t.expect("started", t.starts, [A])


def other_client(t):
    """Another program creates and starts a call: it is started once, and is in the list."""
    yield from begin(t)
    call = Call(t.mm, A, OUT, UNKNOWN)
    yield 0.5
    t.expect("started by the daemon", t.starts, [])
    if call.state == UNKNOWN:
        call.Start(lambda: None, lambda error: None)
    call.change(ACTIVE)
    yield 1.4
    yield from end(t)
    t.expect_rows((A, OUT, 1))


def modem_daemon_restarts(t):
    """The call goes on while the modem daemon is restarted."""
    yield from begin(t)
    Call(t.mm, A, IN, RINGING_IN)
    yield 0.3
    t.mm.call().change(ACTIVE)
    yield 0.3
    t.kill("modem-daemon")
    yield from t.daemon("modem-daemon")
    yield 1.4
    yield from end(t)
    t.expect("started", t.starts, [])
    t.expect_rows((A, IN, 1))


def telephony_daemon_restarts(t):
    yield from begin(t)
    yield from t.talk()
    t.kill("kde-telephony-daemon")
    yield from t.daemon("kde-telephony-daemon")
    yield from end(t)
    t.expect("started", t.starts, [A])
    t.expect_rows((A, OUT, 1))


def lost_active(t):
    """ModemManager disappears during a call and does not come back."""
    yield from begin(t)
    yield from t.talk()
    t.mm.crash()
    yield 0.6
    t.expect_rows((A, OUT, 1))


def lost_dialing(t):
    yield from begin(t)
    yield from t.dial()
    t.mm.crash()
    yield 0.6
    t.expect_rows((A, OUT, 0))


def lost_ringing(t):
    yield from begin(t)
    Call(t.mm, A, IN, RINGING_IN)
    yield 0.3
    t.mm.crash()
    yield 0.6
    t.expect_rows((A, IN, 0))
    t.expect("missed", t.notes.count("Missed call"), 1)


def lost_two(t):
    yield from begin(t)
    yield from t.talk()
    t.mm.call().change(HELD)
    Call(t.mm, B, IN, WAITING)
    yield 0.2
    t.mm.call(B).change(ACTIVE)
    yield 1.4
    t.mm.crash()
    yield 0.6
    t.expect_rows((A, OUT, 1), (B, IN, 1))


def lost_modem(t):
    """The modem is reset, ModemManager stays."""
    yield from begin(t)
    yield from t.talk()
    t.mm.lose_modem()
    yield 0.6
    t.expect_rows((A, OUT, 1))


def lost_after_end(t):
    """ModemManager disappears after the end of the call, before the call was deleted."""
    yield from begin(t)
    yield from t.talk()
    t.keeps_calls = True
    yield from end(t)
    t.mm.crash()
    yield 0.6
    t.expect_rows((A, OUT, 1))


def goes_on_outgoing(t):
    """The call outlives ModemManager, which finds it on the modem: one call, one entry, its time is the whole one."""
    yield from begin(t)
    yield from t.talk()
    yield from t.restart((A, OUT, ACTIVE))
    yield 1.2
    yield from end(t)
    t.expect("started", t.starts, [A])
    t.expect_rows((A, OUT, 3))


def goes_on_incoming(t):
    yield from begin(t)
    Call(t.mm, A, IN, RINGING_IN)
    yield 0.2
    t.mm.call().change(ACTIVE)
    yield 1.4
    yield from t.restart((A, IN, ACTIVE))
    yield from end(t)
    t.expect_rows((A, IN, 2))


def goes_on_twice(t):
    """Two restarts during one call."""
    yield from begin(t)
    yield from t.talk()
    yield from t.restart((A, OUT, ACTIVE))
    yield from t.restart((A, OUT, ACTIVE))
    yield from end(t)
    t.expect("started", t.starts, [A])
    t.expect_rows((A, OUT, 3))


def goes_on_two(t):
    """Two calls outlive ModemManager, in another order."""
    yield from begin(t)
    yield from t.talk()
    t.mm.call().change(HELD)
    Call(t.mm, B, IN, WAITING)
    yield 0.2
    t.mm.call(B).change(ACTIVE)
    yield 1.2
    yield from t.restart((B, IN, ACTIVE), (A, OUT, HELD))
    yield from end(t, B)
    yield from end(t, A)
    rows = sorted(t.rows())
    t.expect("list of calls", [row[:2] for row in rows], [(A, OUT), (B, IN)])


def goes_on_other_form(t):
    """The modem reports the number in another form than it was dialled."""
    yield from begin(t)
    yield from t.talk()
    yield from t.restart((A.replace("+49", "0"), OUT, ACTIVE))
    yield from end(t, A.replace("+49", "0"))
    t.expect("started", t.starts, [A])
    t.expect_rows((A, OUT, 2))


def goes_on_answered_meanwhile(t):
    """Dialled before, answered while ModemManager was away."""
    yield from begin(t)
    yield from t.dial()
    yield from t.restart((A, OUT, ACTIVE))
    yield 1.2
    yield from end(t)
    t.expect("started", t.starts, [A])
    t.expect_rows((A, OUT, 1))


def rings_on(t):
    """It still rings when ModemManager is back, and is answered then."""
    yield from begin(t)
    Call(t.mm, A, IN, RINGING_IN)
    yield 0.3
    yield from t.restart((A, IN, RINGING_IN))
    t.app("accept", "", t.mm.call().path)
    yield 1.4
    yield from end(t)
    t.expect_rows((A, IN, 1))


def new_call_after_loss(t):
    """The call ended with ModemManager. The next one with the same number is another call."""
    yield from begin(t)
    yield from t.talk()
    yield from t.restart()
    yield from t.talk()
    yield from end(t)
    t.expect("started", t.starts, [A, A])
    t.expect_rows((A, OUT, 1), (A, OUT, 1))


def double_end(t):
    """Not known from the real ModemManager: the end of a call is reported twice."""
    yield from begin(t)
    yield from t.talk()
    t.keeps_calls = True
    t.mm.call().change(TERMINATED)
    yield 0.2
    t.mm.call().StateChanged(ACTIVE, TERMINATED, 0)
    yield 0.4
    t.expect_rows((A, OUT, 1))


SCENARIOS = [dial_answered, dial_twice, dial_refused, dial_in_front, dial_without_service, dial_without_modem,
             dial_without_voice, dial_no_call, dial_no_answer, dial_not_allowed, dial_hung_up, dial_busy_after_ringing, lost_starting,
             name_is_no_markup, both_ring, both_ring_reject, both_ring_accept, incoming_answered, incoming_missed, missed_twice, announced_again,
             found_unknown_at_start, found_unknown_after_restart, other_client, modem_daemon_restarts,
             telephony_daemon_restarts, lost_active, lost_dialing, lost_ringing, lost_two, lost_modem, lost_after_end, goes_on_outgoing, goes_on_incoming, goes_on_twice,
             goes_on_two, goes_on_other_form, goes_on_answered_meanwhile, rings_on, new_call_after_loss, double_end]


def one(build, scenario, verbose):
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    test = Test(build, scenario.__name__, verbose)
    test.run(scenario)
    return scenario.__name__, test.problems, test.lines


def main():
    names = {scenario.__name__: scenario for scenario in SCENARIOS}
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("build")
    parser.add_argument("-v", action="store_true", help="show the events, and the logs of the daemons for a failure")
    parser.add_argument("-j", type=int, default=6)
    parser.add_argument("scenario", nargs="*", metavar="scenario", help=", ".join(names))
    args = parser.parse_args()
    unknown = [name for name in args.scenario if name not in names]
    if unknown:
        parser.error("no such scenario: " + " ".join(unknown))
    failed = 0
    chosen = [names[name] for name in args.scenario] or SCENARIOS
    # one process per scenario: a closed bus connection of one must not disturb another
    with concurrent.futures.ProcessPoolExecutor(args.j, max_tasks_per_child=1) as pool:
        for future in [pool.submit(one, os.path.abspath(args.build), scenario, args.v) for scenario in chosen]:
            name, problems, lines = future.result()
            print("%-28s %s" % (name, "FAIL" if problems else "ok"))
            for problem in problems:
                print("    " + problem)
            if args.v:
                print("\n".join("    " + line for line in lines))
            failed += bool(problems)
    print("%d of %d ok" % (len(chosen) - failed, len(chosen)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
