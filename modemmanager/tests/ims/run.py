#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests for voice over IMS in ModemManager: the common part, with a plugin and modems that exist only here.

usage: run.py <build directory of build.sh> [-v] [-j N] [--keep DIR] [scenario...]

Uses the simulated modem and the test bench of ../calls/run.py; see there. mm-plugin-ims-test.c controls it with invented
commands. Each scenario has a private D-Bus daemon with the policy file of ModemManager, a made up polkit and logind on it,
and a directory of its own for the settings of the phone model and the wishes stored for the SIM cards. All identifiers are
invented.
"""

import argparse
import concurrent.futures
import importlib.util
import os
import re
import shutil
import stat
import subprocess
import sys

from gi.repository import Gio, GLib

sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location("calls", os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                                    "../calls/run.py"))
calls = importlib.util.module_from_spec(spec)
spec.loader.exec_module(calls)
Failed, pause, MM = calls.Failed, calls.pause, calls.MM
IMS = "io.github.masterxq.ModemManager1.Modem.Ims"
MODEL, OWNER = "usr/share/tuxling/default/tuxling-ims", "etc/default/tuxling-ims"
STORE = "var/lib/ModemManager/ims"
CARD_A, CARD_B, CARD_C = "8949000000000000001", "8949000000000000002", "8949000000000000003"
BOTH = "IMS_VOLTE=yes\nIMS_VOWIFI=yes\n"
ANSWERS = ["unknown", "no", "yes", "pending"]
REASONS = ["unknown", "none", "timeout", "error", "not-supported", "not-provisioned", "version-mismatch", "no-network",
           "data-rejected", "epdg-unreachable", "sim-rejected", "registration-rejected", "registration-expired",
           "tunnel-lost"]
LTE, WLAN = 0, 1
BUSY = "+CME ERROR: 14"
SERVICES = """<node>
 <interface name="org.freedesktop.login1.Manager">
  <method name="Inhibit"><arg type="s" direction="in"/><arg type="s" direction="in"/><arg type="s" direction="in"/>
   <arg type="s" direction="in"/><arg type="h" direction="out"/></method>
  <signal name="PrepareForSleep"><arg type="b"/></signal>
 </interface>
 <interface name="org.freedesktop.PolicyKit1.Authority">
  <method name="CheckAuthorization"><arg type="(sa{sv})" direction="in"/><arg type="s" direction="in"/>
   <arg type="a{ss}" direction="in"/><arg type="u" direction="in"/><arg type="s" direction="in"/>
   <arg type="(bba{ss})" direction="out"/></method>
  <signal name="Changed"/>
 </interface>
</node>"""


class Modem(calls.Modem):
    def __init__(self, tag, log, iccid):
        super().__init__(tag, log)
        self.iccid = iccid
        self.can = (1, 1)
        self.wish = None        # as the modem got it last
        self.reports = False
        self.shares = None      # the modem of the other SIM: no change of the settings during a call there
        self.status = [(0, 0, 0, 0, 0)] * 2

    def run(self, cmd):
        if cmd == "+CRSM=176,12258,0,0,10":
            digits = (self.iccid + "F" * 20)[:20]
            return self.iccid and '+CRSM: 144,0,"%s"' % "".join(digits[i + 1] + digits[i] for i in range(0, 20, 2))
        if cmd == "H":              # part of the initialization: does not end a call of this modem
            return None
        if cmd == "+XIMS=?":
            return "+XIMS: %d,%d" % self.can
        if cmd == "+XIMS?":
            return "\r\n".join(self.line(a).replace("XIMS", "XIMSS") for a in (LTE, WLAN))
        m = re.fullmatch(r"\+XIMS=(\d),(\d)", cmd)
        if m:
            self.wish = m.group(1) + m.group(2)
        m = re.fullmatch(r"\+XIMSR=(\d)", cmd)
        if m:
            self.reports = m.group(1) == "1"
        return super().run(cmd)

    def command(self, ch, line):
        if re.match(r"AT.XIMS=\d", line):
            self.fail.pop(line[2:], None) if self.fail.get(line[2:]) == BUSY else None
            if self.shares and self.shares.calls:
                self.fail[line[2:]] = BUSY
                if "+XIMS=" in self.hold:
                    self.log("%s -> %s (reply held back)" % (ch, line))
                    self.commands.append(line)
                    self.held.append((ch, "\r\n%s\r\n" % BUSY))
                    return
        super().command(ch, line)

    def line(self, access):
        return "+XIMS: %d,%d,%d,%d,%d,%d" % ((access,) + self.status[access])

    def ims(self, access, supported="yes", registration="unknown", voice="unknown", reason="none", ms=0, report=True):
        """The state changes in the modem, and it reports that if it was asked to."""
        self.status[access] = (ANSWERS.index(supported), ANSWERS.index(registration), ANSWERS.index(voice),
                               REASONS.index(reason), ms)
        if self.reports and report:
            self.urc(self.line(access))

    def registered(self, access, **kw):
        self.ims(access, registration="yes", voice="yes", **kw)

    def asked(self):
        """All commands about IMS so far."""
        return [c for c in self.commands if "XIMS" in c]

    def wishes(self):
        return [c[8:] for c in self.commands if re.fullmatch(r"AT\+XIMS=\d,\d", c)]


class Bench(calls.Bench):
    """Slots are 1 and 2; the modem objects are found by their device."""

    plugin = "ims-test"

    def __init__(self, build, name, verbose, keep):
        super().__init__(build, name, verbose, keep)
        self.modem.service.stop()       # the one of the base class
        self.modem.service.close()
        self.root = os.path.join(self.dir, "root")
        self.modems, self.modem_paths = {}, {}
        self.denied, self.asked_for = set(), []
        self.enable, self.log_options = True, ["--debug", "--test-quick-suspend-resume", "--test-quick-resume-sync-delay=300"]

    def file(self, name, contents):
        path = os.path.join(self.root, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(contents)
        return path

    def begin(self, model=BOTH, cards=(CARD_A,), can=(1, 1)):
        if model is not None:
            self.file(MODEL, model)
        for slot, card in enumerate(cards, 1):
            if card is None:
                continue
            self.modems[slot] = Modem("%d-%s-%d" % (os.getpid(), self.name, slot),
                                      lambda text, slot=slot: self.log("%d: %s" % (slot, text)), card)
            self.modems[slot].can = can
        conf = os.path.join(self.dir, "bus.conf")
        policy = os.path.join(self.build, "../src/data/org.freedesktop.ModemManager1.conf.polkit")
        with open(conf, "w") as f:
            f.write('<busconfig><type>session</type><listen>unix:dir=%s</listen><policy context="default">'
                    '<allow send_destination="*"/><allow receive_sender="*"/></policy><include>%s</include>'
                    '<policy context="default"><allow own="*"/><allow send_destination="%s" send_interface="%s.Test"/>'
                    '</policy></busconfig>' % (self.dir, os.path.realpath(policy), MM, MM))
        self.procs.append(subprocess.Popen(["dbus-daemon", "--config-file", conf, "--nofork", "--print-address=1"],
                                           stdout=subprocess.PIPE, text=True))
        self.address = self.procs[0].stdout.readline().strip()
        self.bus = Gio.DBusConnection.new_for_address_sync(
            self.address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
            None, None)
        for path, info in zip(("/org/freedesktop/login1", "/org/freedesktop/PolicyKit1/Authority"),
                              Gio.DBusNodeInfo.new_for_xml(SERVICES).interfaces):
            self.bus.register_object(path, info, self.service_call, None, None)
        for name in "org.freedesktop.login1", "org.freedesktop.PolicyKit1":
            self.dbus("/", "org.freedesktop.DBus", "RequestName", GLib.Variant("(su)", (name, 0)), "org.freedesktop.DBus")
        self.changes = []
        self.bus.signal_subscribe(MM, "org.freedesktop.DBus.Properties", "PropertiesChanged", None, IMS, 0,
                                  lambda _c, _s, _path, _i, _signal, args: self.changes.append(args.unpack()[1]))
        self.start_manager()

    def service_call(self, _c, _sender, _path, _iface, method, args, invocation):
        if method == "Inhibit":
            fds = Gio.UnixFDList.new()
            read, write = os.pipe()
            fds.append(write)
            os.close(read)
            os.close(write)
            invocation.return_value_with_unix_fd_list(GLib.Variant("(h)", (0,)), fds)
        else:
            action = args.unpack()[1]
            self.asked_for.append(action)
            invocation.return_value(GLib.Variant("((bba{ss}))", ((action not in self.denied, False, {}),)))

    def start_manager(self):
        plugins = self.build + ("/ims-test" if self.plugin == "ims-test" else "/src/plugins")
        self.procs.append(subprocess.Popen(
            [self.build + "/src/ModemManager", "--no-auto-scan", "--test-enable",
             "--test-plugin-dir=" + plugins, "--test-ims-root=" + self.root] + self.log_options,
            env={**os.environ, "DBUS_SESSION_BUS_ADDRESS": self.address, "DBUS_SYSTEM_BUS_ADDRESS": self.address},
            stdout=self.mmlog, stderr=self.mmlog))
        self.wait(self.owned, "ModemManager on the bus")
        self.modem_paths = {}
        for slot, modem in self.modems.items():
            self.request("/org/freedesktop/ModemManager1", MM + ".Test", "SetProfile",
                         GLib.Variant("(ssas)", ("mtk-eccci-sim%d" % slot, self.plugin, modem.names)))
        for slot in self.modems:
            self.wait(lambda: self.find(slot), "modem object %d" % slot, 60)
            self.wait(lambda: self.modem_state(slot) == 3, "modem %d initialized" % slot, 60)
            if self.enable:
                self.radio(slot, True)

    def restart(self):
        self.log("     ModemManager killed")
        manager = self.procs.pop()
        manager.kill()
        manager.wait()
        for m in self.modems.values():
            m.commands.clear()
        self.start_manager()

    def find(self, slot):
        objects = self.dbus("/org/freedesktop/ModemManager1", "org.freedesktop.DBus.ObjectManager",
                            "GetManagedObjects")[0]
        for path, interfaces in objects.items():
            if interfaces.get(MM + ".Modem", {}).get("Device") == "/virtual/mtk-eccci-sim%d" % slot or \
               interfaces.get(MM + ".Modem", {}).get("Device") == "mtk-eccci-sim%d" % slot:
                self.modem_paths[slot] = path
                return path
        return None

    def modem_state(self, slot):
        return self.prop(self.modem_paths[slot], MM + ".Modem", "State")

    def radio(self, slot, on):
        r = self.request(self.modem_paths[slot], MM + ".Modem", "Enable", GLib.Variant("(b)", (on,)))
        self.wait(lambda: r, "Enable", 60)
        if r[0] != "ok":
            raise Failed("Enable: " + r[0])

    def ims(self, slot=1):
        """All properties, None without the interface."""
        try:
            return self.dbus(self.modem_paths[slot], "org.freedesktop.DBus.Properties", "GetAll",
                             GLib.Variant("(s)", (IMS,)))[0] or None
        except GLib.Error as e:
            if "ended" in str(e):
                raise
            return None

    def expect(self, slot=1, seconds=3, **states):
        """volte="offered supported desired registration voice reason", vowifi= the same, pending="""
        def now():
            p = self.ims(slot)
            if not p:
                return None
            r = {n: " ".join([str(p[n.title() + "Offered"])] + [p[n.title() + x] for x in (
                "Supported", "Desired", "Registration", "Voice", "Reason")]) for n in ("volte", "vowifi")}
            r["pending"] = p["ChangePending"]
            return r
        try:
            self.wait(lambda: all(now()[k] == v for k, v in states.items()), "", seconds)
        except (Failed, TypeError):
            raise Failed("modem %d: expected %s, got %s" % (slot, states, now())) from None

    def set(self, desired, slot=1, what="Volte", error=None):
        r = self.request(self.modem_paths[slot], IMS, "Set%sDesired" % what, GLib.Variant("(b)", (desired,)))
        self.wait(lambda: r, "answer")
        if (error is None and r[0] != "ok") or (error and not re.search(error, r[0])):
            raise Failed("Set%sDesired: %s, expected %s" % (what, r[0], error or "ok"))

    def told(self, wish, slot=1):
        """The modem gets exactly these settings from now on ..."""
        m = self.modems[slot]
        try:
            self.wait(lambda: m.wish == wish, "")
        except Failed:
            raise Failed("modem %d: expected the wish %s, got %s" % (slot, wish, m.wish)) from None

    def quiet(self, slot=1, seconds=0.7):
        """... and no more commands about it."""
        before = self.modems[slot].asked()
        pause(seconds)
        if self.modems[slot].asked() != before:
            raise Failed("not expected: %s" % self.modems[slot].asked()[len(before):])

    def is_true(self, condition, text):
        if not condition:
            raise Failed(text)

    def call_states(self, slot=1):
        paths = self.prop(self.modem_paths[slot], MM + ".Modem.Voice", "Calls")
        return sorted(calls.STATES[self.prop(p, MM + ".Call", "State")] for p in paths)

    def call_wait(self, *states, slot=1):
        self.wait(lambda: self.call_states(slot) == sorted(states), "calls %s" % (states,))

    def ring(self, slot=1):
        c = self.modems[slot].call_in(calls.A)
        self.call_wait("ringing-in", slot=slot)
        return c

    def hang_up(self, slot=1):
        self.request(self.modem_paths[slot], MM + ".Modem.Voice", "HangupAll")
        self.wait(lambda: "terminated" in self.call_states(slot) or not self.call_states(slot), "end of the call")

    def sleep(self, on):
        self.bus.emit_signal(None, "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "PrepareForSleep",
                             GLib.Variant("(b)", (on,)))

    def close(self):
        super().close()
        for m in self.modems.values():
            m.service.stop()
            m.service.close()


OFF = "True yes no no no none"
NEW = "True unknown no unknown unknown unknown"
NOT_OFFERED = "False no no no no not-supported"
READY = "True yes yes yes yes none"


# Phone model and modem software

def model_missing(b):
    """No file: no interface, and the modem is asked nothing."""
    b.begin(model=None)
    pause(0.5)
    b.is_true(b.ims() is None, "interface without a phone model")
    b.is_true(b.modems[1].asked() == [], "commands: %s" % b.modems[1].asked())


def model_no(b):
    b.begin(model="IMS_VOLTE=no\nIMS_VOWIFI=maybe\n")
    b.is_true(b.ims() is None, "interface with a phone model that offers nothing")
    b.is_true(b.modems[1].asked() == [], "commands: %s" % b.modems[1].asked())


def model_owner(b):
    b.file(OWNER, "IMS_VOLTE=no\n")
    b.begin()
    b.expect(volte=NOT_OFFERED, vowifi=NEW)


def model_volte_only(b):
    b.begin(model="IMS_VOLTE=yes\n")
    b.expect(volte=NEW, vowifi=NOT_OFFERED)
    b.set(True, what="Vowifi", error="does not offer")
    b.set(True)
    b.told("10")
    b.modems[1].registered(WLAN)        # not offered: ignored
    b.modems[1].registered(LTE)
    b.expect(volte=READY, vowifi=NOT_OFFERED)


def software_volte_only(b):
    b.begin(can=(1, 0))
    b.expect(volte=NEW, vowifi=NOT_OFFERED)


def software_nothing(b):
    b.begin(can=(0, 0))
    b.is_true(b.ims() is None, "interface without support")
    b.is_true(b.modems[1].asked() == ["AT+XIMS=?"], "commands: %s" % b.modems[1].asked())


def plugin_without_ims(b):
    """The plugin mtk-eccci implements nothing: the same commands with and without the phone model."""
    b.plugin, commands = "mtk-eccci", []
    b.begin(cards=(None, CARD_A))       # slot 2 needs no net ports
    for _ in range(2):
        pause(1)
        b.is_true(b.ims(2) is None, "interface without an implementation")
        commands.append(sorted(b.modems[2].commands))
        if len(commands) == 1:
            os.unlink(os.path.join(b.root, MODEL))
            b.modems[2].cfun = 4
            b.restart()
    b.is_true(len(commands[0]) > 20 and commands[0] == commands[1],
              "commands differ: %s" % (set(commands[0]) ^ set(commands[1])))


# Status

def first_start(b):
    b.begin()
    b.told("00")
    b.expect(volte=NEW, vowifi=NEW, pending=False)
    b.is_true(not os.path.exists(os.path.join(b.root, STORE)), "something stored without a wish")
    asked = b.modems[1].asked()
    b.is_true(asked == ["AT+XIMS=?", "AT+XIMSR=1", "AT+XIMS=0,0", "AT+XIMS?"], "commands: %s" % asked)


def switch_on_and_off(b):
    """The registration step by step, both accesses apart."""
    b.begin()
    m = b.modems[1]
    m.ims(LTE, registration="no")
    b.expect(volte=OFF)
    b.changes.clear()
    b.set(True)
    b.told("10")
    b.expect(volte="True yes yes no no none", vowifi=NEW)
    m.ims(LTE, registration="pending")
    b.expect(volte="True yes yes pending no none")
    m.registered(LTE)
    b.expect(volte=READY, vowifi=NEW)
    b.is_true({"VolteDesired": "yes"} in b.changes and {"VolteRegistration": "yes", "VolteVoice": "yes"} in b.changes,
              "signals: %s" % b.changes)
    b.set(True, what="Vowifi")
    b.told("11")
    m.ims(WLAN, registration="no", reason="epdg-unreachable")
    b.expect(volte=READY, vowifi="True yes yes no no epdg-unreachable")
    b.set(False)
    b.told("01")
    b.expect(volte="True yes no yes yes none")      # until the modem confirms the end
    m.ims(LTE, registration="no")
    b.expect(volte=OFF)
    b.quiet()


def reasons(b):
    b.begin()
    for reason in REASONS:
        if reason != "none":
            b.modems[1].ims(LTE, registration="no", reason=reason)
            b.expect(volte="True yes no no no " + reason)
            b.modems[1].ims(LTE, supported="no", registration="no", reason=reason)
            b.expect(volte="True no no no no " + reason)
    b.modems[1].ims(LTE, supported="no", registration="no", reason="none")
    b.expect(volte="True no no no no unknown")


def card_not_provisioned(b):
    """The model offers it, the provider does not: apart from "not offered", and the wish can be changed."""
    b.begin()
    b.modems[1].ims(LTE, supported="no", registration="no", reason="not-provisioned")
    b.expect(volte="True no no no no not-provisioned")
    b.set(True)
    b.expect(volte="True no yes no no not-provisioned")
    b.set(False)
    b.expect(volte="True no no no no not-provisioned")


def voice_needs_registration(b):
    b.begin()
    m = b.modems[1]
    m.ims(LTE, registration="yes", voice="no")
    b.expect(volte="True yes no yes no none")
    m.ims(LTE, registration="no", voice="yes")
    b.expect(volte=OFF)
    m.ims(LTE, registration="unknown", voice="yes")
    b.expect(volte="True yes no unknown unknown none")


def registration_expires(b):
    b.begin()
    m = b.modems[1]
    b.set(True)
    m.registered(LTE, ms=1500)
    m.registered(WLAN)                      # no time known: stays
    b.expect(volte=READY)
    pause(1)
    m.registered(LTE, ms=1500)              # renewed
    pause(1)
    b.expect(volte=READY, seconds=0)
    b.expect(volte="True yes yes unknown unknown registration-expired")
    b.expect(vowifi="True yes no yes yes none")
    m.registered(LTE, ms=60000)
    b.expect(volte=READY)


def late_answer(b):
    """A report during the question at the start is newer than its answer."""
    b.enable = False
    b.begin()
    m = b.modems[1]
    m.ims(LTE, registration="no", reason="no-network")
    m.ims(WLAN, registration="no", reason="no-network")
    m.hold.add("+XIMS?")
    r = b.request(b.modem_paths[1], MM + ".Modem", "Enable", GLib.Variant("(b)", (True,)))
    b.wait(lambda: m.held, "question")
    m.registered(LTE)
    b.expect(volte="True yes no yes yes none")
    m.release()
    b.wait(lambda: r, "Enable")
    b.expect(volte="True yes no yes yes none", vowifi="True yes no no no no-network")


def resume(b):
    """What changed during sleep was not reported: the modem is asked once."""
    b.begin()
    m = b.modems[1]
    b.set(True)
    m.registered(LTE)
    b.expect(volte=READY)
    m.commands.clear()
    b.sleep(True)
    pause(0.5)
    m.ims(LTE, registration="no", reason="registration-rejected", report=False)
    b.expect(volte=READY)
    b.sleep(False)
    b.expect(volte="True yes yes no no registration-rejected", seconds=10)
    b.quiet()
    b.is_true(m.asked() == ["AT+XIMS?"], "commands: %s" % m.asked())
    m.fail["+XIMS?"] = "ERROR"
    m.registered(LTE)
    b.expect(volte=READY)
    b.sleep(True)
    pause(0.5)
    b.sleep(False)
    b.expect(volte="True yes yes unknown unknown error", seconds=10)


def radio_off(b):
    """Without the radio nothing is known; a wish set meanwhile applies when it is on again."""
    b.begin()
    m = b.modems[1]
    m.registered(LTE)
    b.expect(volte="True yes no yes yes none")
    m.hold.add("+XIMSR=0")
    r = b.request(b.modem_paths[1], MM + ".Modem", "Enable", GLib.Variant("(b)", (False,)))
    b.wait(lambda: m.held, "reports off")
    b.expect(volte="True yes no unknown unknown unknown")
    m.reports = True                                        # a late one
    m.registered(LTE)
    pause(0.3)
    b.expect(volte="True yes no unknown unknown unknown", seconds=0)
    m.release()
    b.wait(lambda: r == ["ok"], "radio off", 60)
    m.commands.clear()
    b.set(True)
    b.expect(volte="True yes yes unknown unknown unknown", pending=False)
    b.quiet()
    b.is_true(m.asked() == [], "commands: %s" % m.asked())
    m.ims(LTE, registration="no", report=False)
    b.radio(1, True)
    b.told("10")
    b.expect(volte="True yes yes no no none")
    b.radio(1, False)
    m.wish = None                                           # the modem has forgotten it
    b.radio(1, True)
    b.told("10")


def modem_does_it_all(b):
    """A modem that chooses the access, has its own tunnel and moves calls: the plugin only passes on what it says."""
    b.begin()
    m = b.modems[1]
    b.set(True)
    b.set(True, what="Vowifi")
    b.told("11")
    m.registered(LTE)
    m.ims(WLAN, registration="no", reason="epdg-unreachable")
    b.expect(volte=READY, vowifi="True yes yes no no epdg-unreachable")
    b.is_true(b.ims()["CallAccess"] == "none", "%s" % b.ims())
    b.ring()
    m.urc("+XACCESS: 3")
    b.wait(lambda: b.ims()["CallAccess"] == "lte", "call over LTE")
    # to WLAN, in the call
    m.registered(WLAN)
    m.ims(LTE, registration="no")
    m.urc("+XACCESS: 4")
    b.expect(volte="True yes yes no no none", vowifi=READY)
    b.wait(lambda: b.ims()["CallAccess"] == "wlan", "call over WLAN")
    b.hang_up()
    b.wait(lambda: b.ims()["CallAccess"] == "none", "no call")
    b.is_true(os.listdir(b.root) and not os.path.exists(b.root + "/run"), "a channel or tunnel of the phone")
    # Wi-Fi calling without the radio, and its end
    b.radio(1, False)
    b.expect(volte="True yes yes unknown unknown unknown", vowifi=READY)
    m.ims(WLAN, registration="no", reason="tunnel-lost")
    b.expect(vowifi="True yes yes no no tunnel-lost")
    m.registered(WLAN)
    b.expect(vowifi=READY)
    b.set(False, what="Vowifi")
    b.told("10")
    m.ims(WLAN, registration="no")
    b.expect(vowifi=OFF)


# Wish

def restart(b):
    """The wish is there after a restart, and the status is asked anew."""
    b.begin()
    m = b.modems[1]
    b.set(True)
    b.told("10")
    m.registered(LTE)
    m.wish, m.cfun = None, 4        # it has forgotten everything
    b.restart()
    b.told("10")
    b.expect(volte=READY)
    order = [c for c in m.commands if re.match(r"AT.(XIMSC=|XIMS=\d|CFUN=1)", c)]
    b.is_true(order == ["AT+XIMSC=1,0", "AT+CFUN=1", "AT+XIMS=1,0"], "order: %s" % order)


def two_sims(b):
    b.begin(cards=(CARD_A, CARD_B))
    b.set(True, slot=1)
    b.set(True, slot=2, what="Vowifi")
    b.told("10", slot=1)
    b.told("01", slot=2)
    b.modems[1].registered(LTE)
    b.modems[2].ims(LTE, supported="no", registration="no", reason="not-provisioned")
    b.expect(1, volte=READY, vowifi=NEW)
    b.expect(2, volte="True no no no no not-provisioned", vowifi="True unknown yes unknown unknown unknown")
    b.restart()
    b.expect(1, volte=READY)
    b.expect(2, volte="True no no no no not-provisioned", vowifi="True unknown yes unknown unknown unknown")
    b.told("10", slot=1)
    b.told("01", slot=2)


def cards_change_slots(b):
    """The wish follows the card into the other slot."""
    b.begin(cards=(CARD_A, CARD_B))
    b.set(True, slot=1)
    b.told("10", slot=1)
    b.modems[1].iccid, b.modems[2].iccid = CARD_B, CARD_A
    b.restart()
    b.told("00", slot=1)
    b.told("10", slot=2)
    b.expect(1, volte=NEW)
    b.expect(2, volte="True unknown yes unknown unknown unknown")


def card_replaced(b):
    """Another card while ModemManager runs: off, and nothing left of the registration; with the old card on again."""
    b.begin()
    m = b.modems[1]
    b.set(True)
    m.registered(LTE)
    b.expect(volte=READY)
    for card, wish, desired in (CARD_C, "00", "no"), (CARD_A, "10", "yes"):
        old = b.modem_paths[1]
        m.iccid, m.cfun, m.status = card, 4, [(0, 0, 0, 0, 0)] * 2
        m.wish = None
        m.urc("+XSIM")
        b.wait(lambda: b.find(1) not in (None, old), "new modem object", 30)
        b.wait(lambda: b.modem_state(1) == 3, "modem initialized", 60)
        b.radio(1, True)
        b.told(wish)
        b.expect(volte="True unknown %s unknown unknown unknown" % desired)


def card_unreadable(b):
    b.begin(cards=("",), can=(1, 0))
    b.told("00")
    b.expect(volte="True unknown unknown unknown unknown unknown", vowifi=NOT_OFFERED)
    b.set(True, error="no SIM card")
    b.quiet()


def store_kept_private(b):
    """Neither the card identifier nor its entry in the log, the file is only for its owner."""
    b.log_options = ["--log-level=INFO"]
    b.begin()
    b.set(True)
    b.told("10")
    path = os.path.join(b.root, STORE)
    b.is_true(stat.S_IMODE(os.stat(path).st_mode) == 0o600, "mode of the file")
    b.is_true(stat.S_IMODE(os.stat(os.path.dirname(path)).st_mode) == 0o700, "mode of the directory")
    contents = open(path).read()
    entry = re.search(r"\[sim (\w+)\]", contents).group(1)
    b.mmlog.flush()
    log = open(b.mmlog.name).read()
    b.is_true("wanted for this SIM card" in log, "nothing logged")
    b.is_true(CARD_A not in contents and CARD_A not in log and entry[:12] not in log, "the card can be identified")


def store_damaged(b):
    b.file(STORE, "[store\n")
    b.begin()
    b.expect(volte=NEW)
    b.set(True)
    b.told("10")
    b.restart()
    b.expect(volte="True unknown yes unknown unknown unknown")


def store_unreadable(b):
    os.makedirs(os.path.join(b.root, STORE))
    b.begin()
    b.expect(volte="True unknown unknown unknown unknown unknown")
    b.told("00")
    b.set(True, error="cannot be stored")
    b.expect(volte="True unknown unknown unknown unknown unknown")
    b.quiet()


def not_authorized(b):
    """Protected by the same rule as the other settings of the modem."""
    b.begin()
    b.denied.add(MM + ".Device.Control")
    b.asked_for.clear()
    b.set(True, error="not authorized")
    b.set(True, what="Vowifi", error="not authorized")
    b.is_true(b.asked_for == [MM + ".Device.Control"] * 2, "rules: %s" % b.asked_for)
    b.expect(volte=NEW, vowifi=NEW)
    b.is_true(not os.path.exists(os.path.join(b.root, STORE)), "stored")


def modem_refuses(b):
    b.begin()
    m = b.modems[1]
    m.ims(LTE, registration="no")
    m.fail["+XIMS=1,0"] = "ERROR"
    b.set(True)
    b.expect(volte="True yes yes unknown unknown error", pending=False)
    m.ims(LTE, registration="no")
    b.expect(volte="True yes yes no no error")
    b.quiet()
    m.fail.clear()
    b.set(False)
    b.told("00")
    b.set(True)
    b.told("10")
    m.ims(LTE, registration="no")
    b.expect(volte="True yes yes no no none")


def changed_quickly(b):
    """Several changes while the modem still works on the first: one more command, with the last one."""
    b.begin()
    m = b.modems[1]
    m.commands.clear()
    m.hold.add("+XIMS=")
    b.set(True)
    b.wait(lambda: m.held, "command")
    b.set(False)
    b.set(True, what="Vowifi")
    b.set(True)
    b.set(False)
    m.release()
    b.told("01")
    b.quiet()
    b.is_true(m.wishes() == ["1,0", "0,1"], "wishes: %s" % m.wishes())


# Calls

def call_running(b):
    """A change during a call reaches the modem after the end of the call."""
    b.begin(cards=(CARD_A, CARD_B))
    m = b.modems[1]
    m.commands.clear()
    c = b.ring()
    b.set(True)
    b.expect(1, volte="True unknown yes unknown unknown unknown", pending=True)
    b.quiet()
    path = b.prop(b.modem_paths[1], MM + ".Modem.Voice", "Calls")[0]
    b.request(path, MM + ".Call", "Accept")
    b.call_wait("active")
    b.expect(1, pending=True)
    b.quiet(seconds=2.5)
    b.is_true(m.wishes() == [], "during the call: %s" % m.wishes())
    b.set(True, slot=2)                     # a call of the other SIM is none of its business
    b.told("10", slot=2)
    b.expect(2, pending=False)
    b.is_true(c in m.calls, "the call has ended")
    b.hang_up()
    b.told("10")
    b.expect(1, pending=False)
    b.quiet()
    b.is_true(m.wishes() == ["1,0"], "wishes: %s" % m.wishes())


def call_change_taken_back(b):
    b.begin()
    m = b.modems[1]
    m.commands.clear()
    b.ring()
    b.set(True)
    b.expect(pending=True)
    b.set(False)
    b.expect(pending=False)
    b.hang_up()
    b.quiet()
    b.is_true(m.wishes() == [], "wishes: %s" % m.wishes())


def call_outgoing_not_started(b):
    """A call object that was never dialled does not hold up anything."""
    b.begin()
    b.dbus(b.modem_paths[1], MM + ".Modem.Voice", "CreateCall",
           GLib.Variant("(a{sv})", ({"number": GLib.Variant("s", calls.A)},)))
    b.set(True)
    b.told("10")


def call_during_restart(b):
    """ModemManager starts during a call and makes no object for it: the settings wait for its end nevertheless."""
    b.begin()
    m = b.modems[1]
    b.set(True)
    b.told("10")
    c = m.add(True, calls.A, 0)
    b.restart()
    b.expect(pending=True)
    b.quiet()
    m.urc("+XCALLS")                        # any other change
    b.quiet()
    b.is_true(m.wishes() == [], "during the call: %s" % m.wishes())
    b.expect(pending=True)
    m.calls.remove(c)
    m.urc("+XCALLS")
    b.wait(lambda: m.wishes() == ["1,0"], "settings after the call")
    b.expect(pending=False)


def call_on_the_other_sim(b, change=True):
    """The modem cannot change the settings of SIM 1 during a call on SIM 2 (MM_CORE_ERROR_RETRY)."""
    b.begin(cards=(CARD_A, CARD_B))
    m, other = b.modems[1], b.modems[2]
    m.shares = other
    m.registered(LTE)
    b.expect(1, volte="True yes no yes yes none")
    m.commands.clear()
    b.ring(slot=2)
    if change:
        b.set(True)
        b.expect(1, volte=READY, pending=True)          # no error, nothing forgotten
        b.is_true(m.wishes() == ["1,0"], "wishes: %s" % m.wishes())
        b.quiet(seconds=2.5)
    return m, other


def end_on_the_other_sim(b, m):
    b.hang_up(slot=2)
    m.urc("+XIMSA")


def retry_once(b):
    m, _ = call_on_the_other_sim(b)
    end_on_the_other_sim(b, m)
    b.expect(1, volte=READY, pending=False)
    m.urc("+XIMSA")                                     # nothing left to do
    b.quiet()
    b.is_true(m.wishes() == ["1,0"] * 2, "wishes: %s" % m.wishes())


def retry_taken_back(b):
    m, _ = call_on_the_other_sim(b)
    b.set(False)
    b.expect(1, volte="True yes no yes yes none", pending=False)
    end_on_the_other_sim(b, m)
    b.quiet()
    b.is_true(m.wishes() == ["1,0"], "wishes: %s" % m.wishes())


def retry_several_times(b):
    m, _ = call_on_the_other_sim(b)
    for n in 2, 3, 4:
        m.urc("+XIMSA")
        b.wait(lambda: len(m.wishes()) == n, "attempt %d" % n)
        b.expect(1, pending=True)
    b.changes.clear()
    end_on_the_other_sim(b, m)
    b.expect(1, pending=False)
    b.quiet()
    b.is_true(m.wishes() == ["1,0"] * 5, "wishes: %s" % m.wishes())
    b.is_true([c for c in b.changes if "ChangePending" in c] == [{"ChangePending": False}], "signals: %s" % b.changes)


def retry_with_the_latest_wish(b):
    m, _ = call_on_the_other_sim(b)
    b.set(True, what="Vowifi")
    b.expect(1, pending=True)
    end_on_the_other_sim(b, m)
    b.expect(1, pending=False)
    b.quiet()
    b.is_true(m.wishes() == ["1,0", "1,1", "1,1"], "wishes: %s" % m.wishes())


def retry_report_overtakes_the_answer(b):
    """The call ends while "not now" is still on its way: one more attempt, not none."""
    m, _ = call_on_the_other_sim(b, change=False)
    m.hold.add("+XIMS=")
    b.set(True)
    b.wait(lambda: m.held, "command")
    end_on_the_other_sim(b, m)
    b.quiet()
    m.release()
    b.wait(lambda: len(m.wishes()) == 2, "second attempt")
    b.expect(1, pending=False)
    b.quiet()
    b.is_true(m.wishes() == ["1,0"] * 2, "wishes: %s" % m.wishes())


def retry_waits_for_own_call(b):
    """A call on SIM 1 as well: its end is another occasion, without a report."""
    m, other = call_on_the_other_sim(b)
    b.ring(slot=1)
    end_on_the_other_sim(b, m)
    b.quiet()
    b.expect(1, pending=True)
    b.is_true(m.wishes() == ["1,0"], "wishes: %s" % m.wishes())
    b.hang_up(slot=1)
    b.expect(1, pending=False)
    b.quiet()
    b.is_true(m.wishes() == ["1,0"] * 2, "wishes: %s" % m.wishes())


def retry_radio_off_and_on(b):
    m, _ = call_on_the_other_sim(b)
    b.radio(1, False)
    b.expect(1, volte="True yes yes unknown unknown unknown", pending=False)
    m.urc("+XIMSA")
    b.quiet()
    b.is_true(m.wishes() == ["1,0"], "wishes: %s" % m.wishes())
    b.radio(1, True)                                    # still that call
    b.expect(1, pending=True)
    end_on_the_other_sim(b, m)
    b.expect(1, pending=False)
    b.quiet()
    b.is_true(m.wishes() == ["1,0"] * 3, "wishes: %s" % m.wishes())


def retry_modem_disappears(b, held=False):
    """The modem object goes away with a wish that waits, or with the command under way; the new one starts over."""
    m, _ = call_on_the_other_sim(b, change=not held)
    if held:
        m.hold.add("+XIMS=")
        b.set(True)
        b.wait(lambda: m.held, "command")
        m.hold.clear()                                  # no answer to this one, ever
        m.held.clear()
    old = b.modem_paths[1]
    m.cfun = 4
    m.urc("+XSIM")
    b.wait(lambda: b.find(1) not in (None, old), "new modem object", 30)
    b.wait(lambda: b.modem_state(1) == 3, "modem initialized", 60)
    b.expect(1, volte="True unknown yes unknown unknown unknown", pending=False)
    m.urc("+XIMSA")
    m.commands.clear()
    b.radio(1, True)
    b.expect(1, pending=True)
    end_on_the_other_sim(b, m)
    b.expect(1, pending=False)
    b.quiet()
    b.is_true(m.wishes() == ["1,0"] * 2, "wishes: %s" % m.wishes())


def retry_modem_disappears_during_command(b):
    retry_modem_disappears(b, held=True)


def run_one(build, name, verbose, keep):
    b, error = Bench(build, name, verbose, keep), None
    try:
        globals()[name](b)
        b.mmlog.flush()
        bad = [line for line in open(b.mmlog.name, errors="replace") if re.search(r"CRITICAL|g_object_notify|assertion", line)]
        if bad:
            error = "log: " + bad[0].strip()
    except Failed as e:
        error = str(e)
    except Exception as e:      # noqa: the other scenarios go on
        error = repr(e)
    finally:
        b.close()
    return error


def main():
    scenarios = [n for n, f in globals().items() if callable(f) and getattr(f, "__code__", None) and
                 f.__code__.co_varnames[:1] == ("b",) and f.__code__.co_argcount - len(f.__defaults__ or ()) == 1 and n != "call_on_the_other_sim"]
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("build")
    p.add_argument("-v", action="store_true", help="show the AT traffic")
    p.add_argument("-j", type=int, default=8, help="scenarios at the same time (default 8)")
    p.add_argument("--keep", help="write AT traffic (.at) and log (.mm) of every scenario to this directory")
    p.add_argument("scenario", nargs="*", choices=scenarios + [[]], metavar="scenario")
    a = p.parse_args()
    names, failed = a.scenario or scenarios, 0
    with concurrent.futures.ProcessPoolExecutor(a.j) as pool:
        jobs = [pool.submit(run_one, os.path.abspath(a.build), n, a.v, a.keep) for n in names]
        for name, job in zip(names, jobs):
            error = job.result()
            failed += bool(error)
            print("FAILED %s: %s" % (name, error) if error else "ok     " + name, flush=True)
    print("%d of %d scenarios failed" % (failed, len(names)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
