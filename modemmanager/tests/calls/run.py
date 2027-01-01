#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Call tests for ModemManager with the plugin mtk-eccci: a simulated modem behind two AT channels.

usage: run.py <build directory of build.sh> [-v] [--trace FILE] [--keep DIR] [scenario...]

Starts a private D-Bus daemon and ModemManager from the build directory (test profile, no udev, no real device) and a
modem on two abstract sockets: commands on one, unsolicited messages on the other, as on the device. Every
scenario starts a new ModemManager. All numbers are invented.

Scenarios "one_*" have a single call. Their trace (state changes, AT commands for calls, final calls) shows what a patch
changes for it: compare the files of two builds written with --trace. Scenarios "two_*" have a second incoming call.
Those listed in LATER need changes that are not made yet: they are run and reported, but do not fail the run.
"""

import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

import gi
from gi.repository import Gio, GLib

MM = "org.freedesktop.ModemManager1"
A = "4930123401"    # invented, international without '+', as the modem reports it
B = "4930123402"
STATES = ["unknown", "dialing", "ringing-out", "ringing-in", "active", "held", "waiting", "terminated"]
REASONS = ["unknown", "outgoing-started", "incoming-new", "accepted", "terminated", "refused-or-busy", "error",
           "audio-setup-failed", "transferred", "deflected"]

REPLIES = [
    (r"\+CPIN\?", lambda m: "+CPIN: " + ("SIM PIN" if m.pin else "READY")),
    (r"\+CFUN\?", lambda m: "+CFUN: %d" % m.cfun),
    (r"\+CGMI", "Simulated"), (r"\+CGMM", "Simulated"), (r"\+CGMR", "1"),
    (r"\+CGSN", "001100110011002"),
    (r"\+CIMI", "001010000000001"),
    (r"\+GCAP", "+GCAP: +CGSM"),
    (r"\+CREG\?", "+CREG: 2,1"), (r"\+CGREG\?", "+CGREG: 2,1"), (r"\+CEREG\?", "+CEREG: 2,1"),
    (r"\+CSQ", "+CSQ: 20,99"),
    (r"\+CSCS=\?", '+CSCS: ("IRA","GSM","UCS2")'), (r"\+CSCS\?", '+CSCS: "IRA"'),
    (r"\+CPMS=\?", '+CPMS: ("SM","ME"),("SM","ME"),("SM","ME")'),
    (r"\+CPMS=.*", "+CPMS: 0,20,0,20,0,20"),
    (r"\+CCWA=1,2", "+CCWA: 0, 1\r\n\r\n+CCWA: 0, 2\r\n\r\n+CCWA: 0, 4"),     # with the blanks of the device
    (r"\+CLCC", lambda m: m.clcc()),
    (r"\+CEN\?", lambda m: "\r\n\r\n".join(["+CEN1:1,262,02"] + ["+CEN2:%d,%s" % x for x in m.emergency]) if m.emergency else "+CEN1:0"),
]


class Call:
    def __init__(self, idx, incoming, number, stat):
        self.idx, self.incoming, self.number, self.stat = idx, incoming, number, stat


class Modem:
    """The AT side; a scenario changes it with the methods below. Order and grouping of the reports of an incoming, an
    answered, a waiting and an ended call as recorded on the device; held (type 131) and the reports around AT+CHLD=1/2
    are assumed."""

    def __init__(self, tag, log):
        self.log = log
        self.cfun, self.calls, self.commands = 4, [], []
        self.progress = True    # +ECPI reports
        self.hold = set()       # command prefixes whose reply is held back until release()
        self.held = []
        self.emergency = []     # numbers of the network: category, number
        self.fail = {}          # command -> error instead of the reply
        self.pin = None         # the SIM is locked with it
        self.conns = {}
        self.primary = None     # ModemManager picks the command channel itself: the one that gets AT+CLCC
        self.service = Gio.SocketService()
        self.names = []
        for ch in ("1", "2"):
            name = "abstract:mm-calls-%s-%s" % (tag, ch)
            addr = Gio.UnixSocketAddress.new_with_type(list(name.encode()), Gio.UnixSocketAddressType.ABSTRACT)
            self.service.add_address(addr, Gio.SocketType.STREAM, Gio.SocketProtocol.DEFAULT, None)
            self.names.append(name)
        self.service.connect("incoming", self.incoming)
        self.service.start()

    # transport
    def incoming(self, _service, conn, _source):
        ch = conn.get_local_address().get_path()[-1]
        self.conns[ch] = conn
        self.read(conn, ch, b"")
        return False

    def read(self, conn, ch, buf):
        def done(stream, res):
            try:
                data = stream.read_bytes_finish(res).get_data()
            except GLib.Error:
                return
            if not data:
                return
            rest = buf + data
            while b"\r" in rest:
                line, rest = rest.split(b"\r", 1)
                line = line.strip(b"\n").decode()
                if line:
                    self.command(ch, line)
            self.read(conn, ch, rest)
        conn.get_input_stream().read_bytes_async(4096, GLib.PRIORITY_DEFAULT, None, done)

    def send(self, ch, text):
        self.log("%s <- %s" % (ch, text.strip().replace("\r\n", " | ")))
        try:
            self.conns[ch].get_output_stream().write_all(text.encode(), None)
        except GLib.Error:
            pass

    def urc(self, *lines):
        """Several lines: read in one piece."""
        if any(lines):
            self.send("2" if self.primary == "1" else "1", "".join("\r\n%s\r\n" % x for x in lines if x))

    # commands
    def command(self, ch, line):
        self.log("%s -> %s" % (ch, line))
        cmd = line[2:]
        if cmd == "+CLCC":
            self.primary = ch
        self.commands.append(line)
        if self.pin and cmd == '+CPIN="%s"' % self.pin:
            self.pin = None
        if cmd in self.fail:
            self.send(ch, "\r\n%s\r\n" % self.fail[cmd])
            return
        body, after = self.run(cmd), None
        if callable(body):
            body, after = None, body
        reply = ("\r\n%s\r\n" % body if body else "") + "\r\nOK\r\n"
        if any(cmd.startswith(p) for p in self.hold):
            self.log("     (reply held back)")
            self.held.append((ch, reply))
        else:
            self.send(ch, reply)
        if after:
            after()

    def release(self):
        held, self.held, self.hold = self.held, [], set()
        for ch, reply in held:
            self.send(ch, reply)

    def run(self, cmd):
        """Returns the text of the reply, or what follows it."""
        m = re.match(r"\+CFUN=(\d)", cmd)
        if m:
            self.cfun = int(m.group(1))
        elif cmd.startswith("D"):
            c = self.add(False, re.sub(r"[^+\d]", "", cmd[1:]), 2)
            return lambda: self.urc(self.ecpi(c, 130))
        elif cmd == "A":
            return lambda: [self.connect(c) for c in self.calls if c.stat == 4]
        elif re.fullmatch(r"\+CHLD=1\d", cmd):
            self.end(next(c for c in self.calls if c.idx == int(cmd[7:])), 0, own=True)
        elif cmd == "+CHLD=2":
            return lambda: self.urc(*[self.ecpi(c, self.set(c, 1 if c.stat == 0 else 0)) for c in self.calls])
        elif cmd == "+CHLD=1":
            for c in [c for c in self.calls if c.stat == 0]:
                self.end(c, 0, own=True, ring=False)
            return lambda: [self.connect(c) for c in self.calls]
        elif cmd in ("+CHUP", "+CHLD=6", "H"):
            for c in list(self.calls):
                self.end(c, 0, own=True, ring=False)
        for pattern, reply in REPLIES:
            if re.fullmatch(pattern, cmd):
                return reply(self) if callable(reply) else reply
        return None

    # calls
    def ecpi(self, c, typ, cause=None):
        return self.progress and '+ECPI: %d,%d,0,1,%d,0,"%s",%d,""%s' % (
            c.idx, typ, c.incoming, c.number, 145 if c.number else 128, "" if cause is None else ",%d" % cause)

    def clcc(self):
        return "\r\n".join('+CLCC: %d,%d,%d,0,0,"%s",%d' % (
            c.idx, c.incoming, c.stat, c.number, 145 if c.number else 128) for c in self.calls)

    def add(self, incoming, number, stat):
        idx = next(i for i in range(1, 8) if i not in [c.idx for c in self.calls])
        c = Call(idx, incoming, number, stat)
        self.calls.append(c)
        return c

    def ring(self, c):
        self.urc('+CLIP: "%s",%d,"",0,"",%d' % (c.number, 145 if c.number else 128, 0 if c.number else 1),
                 "+CRING: VOICE")

    def ccwa(self, c):
        return '+CCWA: "%s",%d,1' % (c.number, 145 if c.number else 128)

    def call_in(self, number, together=True):
        """A call from the network: ringing, or waiting while there is another one. The device sends +CCWA and the
        progress report in one piece; how much is read at once is up to the scheduling."""
        c = self.add(True, number, 5 if self.calls else 4)
        self.urc('+EAIC: %d,"%s",145,0,%d,,,0' % (c.idx, number, c.idx))
        pause(0.02)
        if c.stat == 4:
            self.ring(c)
            pause(0.005)
            self.urc(self.ecpi(c, 0), self.ecpi(c, 4))
        elif together:
            self.urc(self.ccwa(c), self.ecpi(c, 0))
        else:
            self.urc(self.ccwa(c))
            pause(0.01)
            self.urc(self.ecpi(c, 0))
        return c

    def set(self, c, stat):
        c.stat = stat
        return 132 if stat == 0 else 131

    def connect(self, c):
        self.urc(self.ecpi(c, self.set(c, 0)), self.ecpi(c, 6))

    def gone(self, c):
        """The end of a waiting call: progress reports only."""
        self.calls.remove(c)
        self.urc(self.ecpi(c, 134), self.ecpi(c, 1, 16))
        pause(0.4)
        self.urc(self.ecpi(c, 1, 16), self.ecpi(c, 133, 16))

    def end(self, c, cause, own=False, ring=True):
        """The end of a connected or single call. The end by the network also comes without index, before type 133."""
        self.calls.remove(c)
        self.urc(self.ecpi(c, 134), not own and self.ecpi(c, 1, cause))
        if not own:
            pause(0.16)
            self.urc("BUSY" if cause == 17 else "NO CARRIER")
        pause(0.25)
        self.urc(self.ecpi(c, 1, cause))
        self.urc(not self.calls and self.ecpi(c, 129, cause), self.ecpi(c, 133, 16 if own else cause))
        if ring and len(self.calls) == 1 and self.calls[0].stat == 5:   # reported anew as a ringing call
            self.calls[0].stat = 4
            self.ring(self.calls[0])


def pause(seconds):
    loop = GLib.MainLoop()
    GLib.timeout_add(int(seconds * 1000), loop.quit)
    loop.run()


class Failed(Exception):
    pass


class Bench:
    device_id = "mtk-eccci-sim2"    # the SIM without the data role: no net ports
    system_policy = False           # the bus has the policy of the package, and lets other users in

    def __init__(self, build, name, verbose, keep):
        self.dir = tempfile.mkdtemp(prefix="mm-calls-")
        self.build, self.keep, self.name, self.verbose = build, keep, name, verbose
        self.lines, self.events, self.paths, self.states, self.procs = [], [], {}, {}, []
        self.start = time.monotonic()
        self.modem = Modem("%d-%s" % (os.getpid(), name), self.log)
        self.mmlog = open(os.path.join(self.dir, "ModemManager.log"), "w")

    def begin(self):
        conf = os.path.join(self.dir, "bus.conf")
        with open(conf, "w") as f:
            f.write('<busconfig><type>session</type><listen>unix:dir=%s</listen><policy context="default">'
                    '<allow send_destination="*"/><allow receive_sender="*"/><allow own="*"/><allow user="*"/></policy>%s</busconfig>' % (self.dir, "<include>%s</include>" % os.path.realpath(
                        self.build + "/../src/data/org.freedesktop.ModemManager1.conf.polkit") if self.system_policy else ""))
        self.procs.append(subprocess.Popen(["dbus-daemon", "--config-file", conf, "--nofork", "--print-address=1"],
                                           stdout=subprocess.PIPE, text=True))
        address = self.procs[0].stdout.readline().strip()
        self.bus = Gio.DBusConnection.new_for_address_sync(
            address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
            None, None)
        self.address = address
        self.bus.signal_subscribe(MM, MM + ".Call", "StateChanged", None, None, 0, self.changed)
        self.bus.signal_subscribe(MM, MM + ".Modem.Voice", "CallAdded", None, None, 0, self.added)
        self.start_manager()

    def start_manager(self):
        self.procs.append(subprocess.Popen(
            [self.build + "/src/ModemManager", "--test-session", "--no-auto-scan", "--test-enable", "--debug",
             "--test-plugin-dir=" + self.build + "/src/plugins"],
            env={**os.environ, "DBUS_SESSION_BUS_ADDRESS": self.address}, stdout=self.mmlog, stderr=self.mmlog))
        self.wait(self.owned, "ModemManager on the bus")
        self.request("/org/freedesktop/ModemManager1", MM + ".Test", "SetProfile",
                     GLib.Variant("(ssas)", (self.device_id, "mtk-eccci", self.modem.names)))
        self.wait(self.object, "modem object", 60)
        if self.modem.pin:
            self.wait(lambda: self.prop(self.path, MM + ".Modem", "State") == 2, "modem locked", 60)
            return
        self.wait(lambda: self.prop(self.path, MM + ".Modem", "State") == 3, "modem initialized", 60)
        self.request(self.path, MM + ".Modem", "Enable", GLib.Variant("(b)", (True,)))
        self.wait(lambda: self.prop(self.path, MM + ".Modem", "State") >= 6, "modem enabled", 90)
        self.wait(lambda: "AT+CLCC" in self.modem.commands, "first call list", 20)
        pause(0.3)
        self.modem.commands.clear()

    def restart(self):
        """ModemManager dies and starts anew; the calls in the modem go on. The first call it finds is call1 again."""
        self.log("     ModemManager killed")
        manager = self.procs.pop()
        manager.kill()
        manager.wait()
        self.paths, self.states = {}, {}
        self.start_manager()

    def log(self, text):
        line = "%8.3f  %s" % (time.monotonic() - self.start, text)
        self.lines.append(line)
        if self.verbose:
            print(line)

    # D-Bus; never a blocking call, the modem runs in the same loop
    def dbus(self, path, iface, method, args=None, name=MM):
        result = []
        self.bus.call(name, path, iface, method, args, None, 0, 10000, None, lambda bus, res: result.append(res))
        while not result:
            GLib.MainContext.default().iteration(True)
        return self.bus.call_finish(result[0]).unpack()

    def sent(self, command):
        return self.modem.commands.count("AT" + command)

    def owned(self):
        return self.dbus("/", "org.freedesktop.DBus", "NameHasOwner", GLib.Variant("(s)", (MM,)),
                         "org.freedesktop.DBus")[0]

    def object(self):
        objects = self.dbus("/org/freedesktop/ModemManager1", "org.freedesktop.DBus.ObjectManager",
                            "GetManagedObjects")[0]
        self.path = next(iter(objects), None)
        return self.path

    def prop(self, path, iface, name):
        return self.dbus(path, "org.freedesktop.DBus.Properties", "Get", GLib.Variant("(ss)", (iface, name)))[0]

    def name_of(self, path):
        return self.paths.setdefault(path, "call%d" % (len(self.paths) + 1))

    def added(self, _c, _s, _p, _i, _signal, args):
        path = args.unpack()[0]
        n = self.name_of(path)
        if n not in self.states:
            self.states[n] = "new"

            def done(bus, res):
                state = STATES[bus.call_finish(res).unpack()[0]]
                if self.states[n] == "new":
                    self.states[n] = state
                    self.event("%s added: %s" % (n, state))
            self.bus.call(MM, path, "org.freedesktop.DBus.Properties", "Get",
                          GLib.Variant("(ss)", (MM + ".Call", "State")), None, 0, 5000, None, done)

    def changed(self, _c, _s, path, _i, _signal, args):
        old, new, reason = args.unpack()
        n = self.name_of(path)
        self.states[n] = STATES[new]
        self.event("%s %s -> %s (%s)" % (n, STATES[old], STATES[new], REASONS[reason]))

    def event(self, text):
        self.events.append(text)
        self.log("     ** " + text)

    def request(self, path, iface, method, args=None):
        """An asynchronous call; the result is a list that gets "ok" or the error."""
        result = []

        def done(bus, res):
            try:
                bus.call_finish(res)
                result.append("ok")
            except GLib.Error as e:
                result.append(e.message)
            self.log("     %s: %s" % (method, result[0]))
        self.log("     %s ..." % method)
        self.bus.call(MM, path, iface, method, args, None, 0, 70000, None, done)
        return result

    def call(self, n, method):
        return self.request(next(p for p, x in self.paths.items() if x == n), MM + ".Call", method)

    def voice(self, method):
        return self.request(self.path, MM + ".Modem.Voice", method)

    def dial(self, number):
        path = self.dbus(self.path, MM + ".Modem.Voice", "CreateCall",
                         GLib.Variant("(a{sv})", ({"number": GLib.Variant("s", number)},)))[0]
        self.name_of(path)
        return self.request(path, MM + ".Call", "Start")

    # time
    def wait(self, cond, what, seconds=10):
        end = time.monotonic() + 2 * seconds    # twice, for a busy computer: only a failure takes longer
        while True:
            try:
                if cond():
                    return
            except GLib.Error:
                pass
            if len(self.procs) > 1 and self.procs[1].poll() is not None:
                raise Failed("ModemManager ended (%s)" % self.procs[1].returncode)
            if time.monotonic() > end:
                raise Failed("not seen: " + what)
            pause(0.02)

    def expect(self, seconds=1.0, **states):
        """The given calls get to these states (and every other known call is terminated) ..."""
        try:
            self.wait(lambda: all(self.states.get(n, "missing") == states.get(n, "terminated")
                                  for n in set(self.states) | set(states)), "", seconds)
        except Failed as e:
            if "ended" in str(e):
                raise
            raise Failed("expected %s, got %s" % (states, self.states)) from None

    def steady(self, seconds=4.5, **states):
        """... and stay there, also over the periodic AT+CLCC (every 2 s)."""
        self.expect(**states)
        before = list(self.events)
        pause(seconds)
        if self.events != before:
            raise Failed("no change expected: %s" % self.events[len(before):])

    def never(self, pattern):
        bad = [e for e in self.events if re.search(pattern, e)]
        if bad:
            raise Failed("must not happen: %s" % bad)

    def trace(self):
        commands = [c for c in self.modem.commands if re.match(r"AT(A|D|H|\+CHLD|\+CHUP|\+EAIC)", c)]
        return ["  " + e for e in self.events] + ["  AT: " + " ".join(commands)] + \
               ["  end: " + " ".join("%s=%s" % s for s in sorted(self.states.items()))]

    def close(self):
        for p in reversed(self.procs):
            p.kill()    # an orderly end would wait 10 s for the modem, which does not answer any more
            p.wait()
        self.mmlog.close()
        self.modem.service.stop()
        self.modem.service.close()
        if self.keep:
            os.makedirs(self.keep, exist_ok=True)
            with open(os.path.join(self.keep, self.name + ".at"), "w") as f:
                f.write("\n".join(self.lines) + "\n")
            shutil.copy(self.mmlog.name, os.path.join(self.keep, self.name + ".mm"))
        shutil.rmtree(self.dir)


# One call

def ringing(b, number=A):
    c = b.modem.call_in(number)
    b.expect(call1="ringing-in")
    return c


def talking(b, number=A):
    c = ringing(b, number)
    b.call("call1", "Accept")
    b.expect(call1="active")
    return c


def one_in_hangup_here(b):
    talking(b)
    b.steady(call1="active")
    b.call("call1", "Hangup")
    b.steady()


def one_in_hangup_there(b):
    c = talking(b)
    b.steady(call1="active")
    b.modem.end(c, 16)
    b.steady()


def one_in_not_answered(b):
    """Repeated ringing, then the caller gives up."""
    c = ringing(b)
    for _ in range(3):
        pause(1.5)
        b.modem.ring(c)
    b.steady(call1="ringing-in")
    b.modem.end(c, 16)
    b.expect(3.5)       # without a progress report from AT+CLCC: NO CARRIER only counts during a conversation
    b.steady()


def one_in_rejected(b):
    ringing(b)
    b.call("call1", "Hangup")
    b.steady()


def one_in_withheld(b):
    c = ringing(b, "")
    pause(2.5)
    b.modem.ring(c)
    b.steady(call1="ringing-in")
    b.call("call1", "Accept")
    b.steady(call1="active")
    b.modem.end(c, 16)
    b.steady()


def one_in_after_another(b):
    """A second call from the same number after the first one."""
    b.modem.end(talking(b), 16)
    b.steady()
    c = b.modem.call_in(A)
    b.steady(call2="ringing-in")
    b.modem.end(c, 16)
    b.steady()


def out(b):
    b.dial("+" + B)
    b.expect(call1="dialing")
    pause(0.3)
    c = b.modem.calls[0]
    c.stat = 3
    b.modem.urc(b.modem.ecpi(c, 2))
    b.expect(call1="ringing-out")
    return c


def one_out_hangup_here(b):
    b.modem.connect(out(b))
    b.steady(call1="active")
    b.call("call1", "Hangup")
    b.steady()


def one_out_hangup_there(b):
    c = out(b)
    b.modem.connect(c)
    b.steady(call1="active")
    b.modem.end(c, 16)
    b.steady()


def one_out_cancelled(b):
    out(b)
    pause(2.5)
    b.call("call1", "Hangup")
    b.steady()


def one_out_busy(b):
    b.modem.end(out(b), 17)
    b.steady()


def one_out_not_answered(b):
    c = out(b)
    b.steady(call1="ringing-out")
    b.modem.end(c, 19)
    b.steady()


# One call without any +ECPI: the call list and the messages without index have to do

def one_noecpi_hangup_here(b):
    b.modem.progress = False
    one_in_hangup_here(b)


def one_noecpi_hangup_there(b):
    b.modem.progress = False
    one_in_hangup_there(b)


def one_noecpi_not_answered(b):
    b.modem.progress = False
    one_in_not_answered(b)


def one_noecpi_out(b):
    m = b.modem
    m.progress = False
    b.dial("+" + B)
    b.expect(call1="dialing")
    pause(0.3)
    m.calls[0].stat = 0             # answered before the first AT+CLCC
    b.expect(5, call1="active")
    b.steady(call1="active")
    m.end(m.calls[0], 16)
    b.expect(3.5)
    b.steady()


def one_noecpi_out_refused(b):
    """The result code of ATD on the command channel."""
    b.modem.progress = False
    b.modem.fail["D+%s;" % B] = "BUSY"
    result = b.dial("+" + B)
    b.expect()
    pause(0.5)
    if not result:
        raise Failed("Start still waits for ATD")
    b.modem.call_in(A)      # the command channel is free again
    b.expect(1.5, call2="ringing-in")


def one_service_query(b):
    """The reply to the query of the call waiting service looks like the report of a waiting call."""
    result = b.request(b.path, MM + ".Modem.Voice", "CallWaitingQuery")
    pause(1)
    if result != ["ok"]:
        raise Failed("CallWaitingQuery: %s" % result)


# One call, messages read late

def one_ring_after_accept(b):
    """A ring is read only after the call was answered."""
    c = talking(b)
    b.modem.urc("+CRING: VOICE")
    b.steady(call1="active")


def one_clip_after_accept(b):
    c = talking(b)
    b.modem.urc('+CLIP: "%s",145,"",0,"",0' % c.number)
    b.steady(call1="active")
    b.never("active -> ringing-in")


def next_call(b):
    """NO CARRIER of a call that ended already is still missing when the next call rings."""
    b.modem.gone(talking(b))
    b.expect()
    b.modem.call_in(B)
    b.expect(call2="ringing-in")


def one_no_carrier_next_rings(b):
    next_call(b)
    b.modem.urc("NO CARRIER")
    b.steady(call2="ringing-in")


def one_no_carrier_next_answered(b):
    next_call(b)
    b.call("call2", "Accept")
    b.expect(call2="active")
    b.modem.urc("NO CARRIER")
    b.steady(call2="active")


def one_end_during_answer(b):
    """The caller hangs up while ATA is under way; its OK comes last."""
    m = b.modem
    ringing(b)
    m.hold.add("A")
    b.call("call1", "Accept")
    b.expect(call1="active")        # from the progress report
    m.end(m.calls[0], 16)
    b.expect()
    m.release()
    b.steady()
    b.never("terminated ->")


# Two calls

def waiting(b, first=A, second=A):
    c1 = talking(b, first)
    pause(3.5)        # AT+CLCC has stopped: nothing corrects a wrong state
    c2 = b.modem.call_in(second)
    b.steady(call1="active", call2="waiting")
    b.never("call1 .*-> (waiting|ringing-in)")
    return c1, c2


def two_same_number(b):
    """6 December 2026: the waiting call took the place of the running one."""
    _, c2 = waiting(b)
    b.modem.gone(c2)
    b.steady(call1="active")


def two_reports_apart(b):
    talking(b)
    pause(3.5)
    b.modem.call_in(A, together=False)
    b.steady(call1="active", call2="waiting")
    b.never("call1 .*-> (waiting|ringing-in)")


def two_reject_at_once(b):
    """Needs the index from the progress report, which comes in one piece with +CCWA."""
    talking(b)
    pause(3.5)
    b.modem.call_in(A)
    b.expect(call1="active", call2="waiting")
    b.call("call2", "Hangup")
    b.steady(call1="active")
    if b.sent("+CHLD=12") != 1 or b.sent("+CHUP"):
        raise Failed("expected AT+CHLD=12 only")


def two_reject_refused(b):
    """The modem refuses to end the waiting call: the running one must not be hung up instead."""
    _, c2 = waiting(b)
    b.modem.fail["+CHLD=12"] = "+CME ERROR: 21"
    b.call("call2", "Hangup")
    pause(1)
    if b.sent("+CHUP"):
        raise Failed("AT+CHUP sent")
    if b.states["call1"] != "active":
        raise Failed("call1 is " + b.states["call1"])
    b.modem.gone(c2)
    b.steady(call1="active")


def two_other_number(b):
    _, c2 = waiting(b, A, B)
    b.modem.gone(c2)
    b.steady(call1="active")


def two_withheld(b):
    _, c2 = waiting(b, "", "")
    b.modem.gone(c2)
    b.steady(call1="active")


def two_hold_and_swap(b):
    waiting(b)
    b.voice("HoldAndAccept")
    b.steady(6.5, call1="held", call2="active")
    b.voice("HoldAndAccept")
    b.steady(6.5, call1="active", call2="held")
    b.voice("HoldAndAccept")
    b.steady(call1="held", call2="active")
    b.call("call2", "Hangup")
    b.steady(call1="held")
    b.voice("HoldAndAccept")
    b.steady(call1="active")
    b.call("call1", "Hangup")
    b.steady()


def two_hangup_and_accept(b):
    waiting(b)
    b.voice("HangupAndAccept")
    b.steady(call2="active")
    b.call("call2", "Hangup")
    b.steady()


def two_hangup_all(b):
    waiting(b)
    b.voice("HangupAll")
    b.steady()


def two_noecpi(b):
    b.modem.progress = False
    _, c2 = waiting(b)
    b.voice("HoldAndAccept")
    b.steady(call1="held", call2="active")
    b.modem.end(c2, 16)
    b.steady(call1="held")


def two_restart(b):
    """ModemManager starts anew with an active and a held call from the same number."""
    waiting(b)
    b.voice("HoldAndAccept")
    b.steady(call1="held", call2="active")
    b.restart()
    pause(1)
    if sorted(b.states.values()) != ["active", "held"]:
        raise Failed("after the restart: %s" % b.states)
    b.steady(**b.states)


def one_out_restart(b, connected=False):
    """ModemManager starts anew while an outgoing call is not answered yet: the call goes on, and can be answered and hung up."""
    b.dial("+" + B)
    b.expect(call1="dialing")
    pause(0.3)
    b.restart()
    b.steady(call1="dialing")
    if b.sent("D+%s;" % B) > 1:
        raise Failed("dialed again")
    if connected:
        b.modem.connect(b.modem.calls[0])
        b.steady(call1="active")
    b.call("call1", "Hangup")
    b.steady()
    if b.modem.calls:
        raise Failed("still in the modem")


def one_out_restart_answered(b):
    one_out_restart(b, connected=True)


def one_out_hung_up_still_listed(b):
    """A call that was hung up while it was dialing is still in the modem's list for a moment: it is no new call."""
    b.dial("+" + B)
    b.expect(call1="dialing")
    pause(0.3)
    c = b.modem.calls[0]
    b.call("call1", "Hangup")
    b.expect()
    b.modem.calls.append(c)
    b.modem.urc("NO CARRIER")       # has the list read
    pause(1)
    b.modem.calls.remove(c)
    b.steady()
    if len(b.states) > 1:
        raise Failed("a second call: %s" % b.states)


def two_accept_twice(b):
    """A second tap while the first command is under way must not swap the calls again."""
    waiting(b)
    b.modem.hold.add("+CHLD=2")
    b.voice("HoldAndAccept")
    pause(0.1)
    b.voice("HoldAndAccept")
    pause(0.3)
    b.modem.release()
    b.steady(call1="held", call2="active")
    if b.sent("+CHLD=2") != 1:
        raise Failed("AT+CHLD=2 sent %d times" % b.sent("+CHLD=2"))


def two_accept_after_first_ended(b):
    """The first call is over in the modem, its reports are still under way: the second one is answered as a single
    call."""
    m = b.modem
    c1, c2 = waiting(b)
    m.calls.remove(c1)
    c2.stat = 4
    b.voice("HoldAndAccept")
    pause(0.3)
    m.urc(m.ecpi(c1, 133, 16))
    b.steady(call2="active")
    if b.sent("+CHLD=2") or b.sent("A") != 2:
        raise Failed("expected ATA")


def two_and_a_third(b):
    """Active, held and waiting: AT+CHLD=2 is not possible, AT+CHLD=1 is."""
    waiting(b)
    b.voice("HoldAndAccept")
    b.steady(call1="held", call2="active")
    b.modem.call_in(B)
    b.expect(call1="held", call2="active", call3="waiting")
    result = b.voice("HoldAndAccept")
    b.steady(call1="held", call2="active", call3="waiting")
    if result == ["ok"] or b.sent("+CHLD=2") != 1:
        raise Failed("a third call was accepted with AT+CHLD=2")


def two_reject(b):
    waiting(b)
    b.call("call2", "Hangup")
    b.steady(call1="active")


def held(b):
    c = talking(b)
    b.voice("HoldAndAccept")            # held: AT+CLCC every 2 s
    b.steady(call1="held")
    return c


def two_list_before_progress(b):
    """AT+CLCC is answered after +CCWA, but before the progress report with the index of the second call."""
    m = b.modem
    held(b)
    c2 = m.add(True, A, 5)
    m.urc(m.ccwa(c2))
    pause(4.5)
    m.urc(m.ecpi(c2, 0))
    b.steady(call1="held", call2="waiting")
    b.never("call1 .*-> (waiting|ringing-in|terminated)")


def two_late_ok_after_end(b):
    """The caller hangs up while AT+CHLD=2 is under way; its OK comes last."""
    m = b.modem
    _, c2 = waiting(b)
    m.hold.add("+CHLD=2")
    b.voice("HoldAndAccept")
    b.expect(call1="held", call2="active")
    m.gone(c2)
    b.expect(call1="held")
    m.release()
    b.steady(call1="held")
    b.never("terminated ->")


def two_first_ends(b):
    """The first caller hangs up, the waiting call goes on ringing."""
    c1, _ = waiting(b)
    b.modem.end(c1, 16)
    b.steady(call2="ringing-in")
    b.never("call2 .*-> terminated")
    b.call("call2", "Accept")
    b.steady(call2="active")


def two_held_ends_there(b):
    c1, _ = waiting(b)
    b.voice("HoldAndAccept")
    b.steady(call1="held", call2="active")
    b.modem.end(c1, 16)
    b.steady(call2="active")


def two_active_ends_there(b):
    _, c2 = waiting(b)
    b.voice("HoldAndAccept")
    b.steady(call1="held", call2="active")
    b.modem.end(c2, 16)
    b.steady(call1="held")


def two_late_no_carrier(b):
    """NO CARRIER of the first call after its type 133: only one call is left in the list."""
    c1, _ = waiting(b)
    b.voice("HoldAndAccept")
    b.steady(call1="held", call2="active")
    b.modem.gone(c1)
    b.modem.urc("NO CARRIER")
    b.steady(call2="active")


def two_first_ends_withheld(b):
    c1, _ = waiting(b, A, "")
    b.modem.end(c1, 16)
    b.steady(call2="ringing-in")


def two_caller_gone_before_accept(b):
    """The waiting caller is gone in the modem, its progress report is still under way: leave the first call alone."""
    m = b.modem
    _, c2 = waiting(b)
    m.calls.remove(c2)
    b.voice("HangupAndAccept")
    pause(0.5)
    m.urc(m.ecpi(c2, 133, 16))
    b.steady(call1="active")


def two_started_during_list(b):
    """A call is started after AT+CLCC was sent, the answer without it is read after that."""
    m = b.modem
    held(b)
    m.hold.add("+CLCC")
    b.wait(lambda: m.held, "call list asked")
    r = b.dial(B)
    b.expect(call1="held", call2="dialing")
    m.release()
    b.steady(call1="held", call2="dialing")
    if r != ["ok"]:
        raise Failed("start: %s" % r)


def two_from_the_number_to_call(b):
    """Someone calls while a call to the same number is created and not started: two calls."""
    path = b.dbus(b.path, MM + ".Modem.Voice", "CreateCall", GLib.Variant("(a{sv})", ({"number": GLib.Variant("s", "+" + A)},)))[0]
    b.name_of(path)
    b.modem.call_in(A)
    b.steady(call1="unknown", call2="ringing-in")


def two_outdated_list(b, together=False):
    """AT+CLCC was answered before the second call, the answer is read after its progress report."""
    m = b.modem
    held(b)
    m.hold.add("+CLCC")
    b.wait(lambda: m.held, "call list asked")
    m.call_in(B, together)
    b.expect(call1="held", call2="waiting")
    m.release()
    b.steady(call1="held", call2="waiting")


def two_outdated_list_together(b):
    two_outdated_list(b, together=True)


def two_outdated_end(b):
    """AT+CLCC still lists the second call, the answer is read after the report of its end."""
    m = b.modem
    waiting(b)
    b.voice("HoldAndAccept")
    b.steady(call1="held", call2="active")
    m.hold.add("+CLCC")
    b.wait(lambda: m.held, "call list asked")
    m.gone(m.calls[1])
    b.expect(call1="held")
    m.release()
    b.steady(call1="held")


def two_created_during_list(b):
    """A call ended, and the next one is created while the list of calls is asked for: it is not on the modem yet, and not over."""
    m = b.modem
    c = m.call_in(A)
    b.expect(call1="ringing-in")
    m.hold.add("+CLCC")
    m.end(c, 16)
    b.wait(lambda: m.held, "call list asked")
    b.expect()
    path = b.dbus(b.path, MM + ".Modem.Voice", "CreateCall", GLib.Variant("(a{sv})", ({"number": GLib.Variant("s", B)},)))[0]
    b.name_of(path)
    m.release()
    pause(0.3)
    r = b.request(path, MM + ".Call", "Start")
    b.steady(call2="dialing")
    b.wait(lambda: r, "answer")


LATER = {}


def run_one(build, name, verbose, keep):
    b, error = Bench(build, name, verbose, keep), None
    try:
        b.begin()
        globals()[name](b)
    except Failed as e:
        error = str(e)
    finally:
        b.close()
    return error, b.trace()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("build")
    p.add_argument("-v", action="store_true", help="show the AT traffic")
    p.add_argument("-j", type=int, default=8, help="scenarios at the same time (default 8)")
    p.add_argument("--trace", help="write the traces of the scenarios with one call to this file")
    p.add_argument("--keep", help="write AT traffic (.at) and log (.mm) of every scenario to this directory")
    p.add_argument("scenario", nargs="*")
    a = p.parse_args()
    names = a.scenario or [n for n in globals() if re.match("(one|two)_", n)]
    failed, traces = 0, []
    with concurrent.futures.ProcessPoolExecutor(a.j) as pool:   # GLib main loops: a process for each scenario
        jobs = [pool.submit(run_one, os.path.abspath(a.build), n, a.v, a.keep) for n in names]
        for name, job in zip(names, jobs):
            error, trace = job.result()
            if name.startswith("one_"):
                traces += [name] + trace
            if not error:
                print("ok     " + name + (" (not expected yet: %s)" % LATER[name] if name in LATER else ""))
            elif name in LATER:
                print("later  %s (%s): %s" % (name, LATER[name], error))
            else:
                failed += 1
                print("FAILED %s: %s" % (name, error))
            sys.stdout.flush()
    if a.trace:
        with open(a.trace, "w") as f:
            f.write("\n".join(traces) + "\n")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
