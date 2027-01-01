#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A phone without hardware: all programs that take part in a call, together. Only the modem, the sound card and the shell are made up.

usage: phone.py <build directory of ../../modemmanager/tests/calls/build.sh> <card.so> [-v] [-j N] [--keep DIR | --keep-failed DIR] [--base DIR] [scenario...]

Runs in the container of run.py with the installed packages: modem-daemon and kde-telephony-daemon of Plasma Dialer, callaudiod, PipeWire,
its PulseAudio server and WirePlumber, and ModemManager of the build directory with the simulated modem of its call tests. card.c is the
sound card. Every scenario has two buses, a home and processes of its own. --base is a tree of tuxling-base: its WirePlumber scripts and
settings for calls run as well, as on the phone.

What has to be true after every call, whatever happened in it (rest()): the card is in a media profile, callaudiod is in its normal mode
with the speaker off and the microphone on, nothing rings or says that there is a call, each call is in the list once, every
program runs, and the next calls work in both directions.

"loss_*": one of the programs is killed and comes back, at rest, while it rings, while it dials or in the call.
"""

import argparse
import concurrent.futures
import importlib.util
import os
import re
import shutil
import signal
import sqlite3
import subprocess
import sys
import time

from gi.repository import Gio, GLib

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("calls", os.path.join(HERE, "../../modemmanager/tests/calls/run.py"))
calls = importlib.util.module_from_spec(spec)
spec.loader.exec_module(calls)
Failed, pause, MM = calls.Failed, calls.pause, calls.MM
A, B, C = "+" + calls.A, "+" + calls.B, "+4930123403"    # invented
IN, OUT, TERMINATED = 1, 2, 7
LIB = "/usr/lib/" + subprocess.run(["gcc", "-dumpmachine"], stdout=subprocess.PIPE, text=True).stdout.strip()
AUDIO = "org.mobian_project.CallAudio"
TEL = "org.kde.telephony."
# as systemd starts them, in this order; the ones after PipeWire end and start with it
SOUND = ["pipewire", "wireplumber", "pipewire-pulse"]
PROGRAMS = {
    "pipewire": ["pipewire"], "wireplumber": ["wireplumber"], "pipewire-pulse": ["pipewire-pulse"], "callaudiod": ["callaudiod"],
    "kde-telephony-daemon": [LIB + "/libexec/kde-telephony-daemon"], "modem-daemon": [LIB + "/libexec/modem-daemon"],
}
NAMES = {"callaudiod": AUDIO, "kde-telephony-daemon": TEL + "DialerUtils", "modem-daemon": TEL + "CallUtils"}
SHELL = """<node>
 <interface name="org.freedesktop.Notifications">
  <method name="Notify"><arg type="s" direction="in"/><arg type="u" direction="in"/><arg type="s" direction="in"/><arg type="s" direction="in"/>
   <arg type="s" direction="in"/><arg type="as" direction="in"/><arg type="a{sv}" direction="in"/><arg type="i" direction="in"/><arg type="u" direction="out"/></method>
  <method name="CloseNotification"><arg type="u" direction="in"/></method>
  <method name="GetCapabilities"><arg type="as" direction="out"/></method>
  <method name="GetServerInformation"><arg type="s" direction="out"/><arg type="s" direction="out"/><arg type="s" direction="out"/><arg type="s" direction="out"/></method>
  <signal name="NotificationClosed"><arg type="u"/><arg type="u"/></signal>
  <signal name="ActionInvoked"><arg type="u"/><arg type="s"/></signal>
 </interface>
 <interface name="org.mpris.MediaPlayer2.Player">
  <method name="Play"/><method name="Pause"/><method name="Stop"/>
  <property name="PlaybackStatus" type="s" access="read"/><property name="CanPause" type="b" access="read"/>
 </interface>
</node>"""


class Phone(calls.Bench):
    card = None

    def __init__(self, build, name, verbose, keep):
        super().__init__(build, name, verbose, keep)
        self.running, self.logs, self.wanted, self.ended = {}, {}, [], []
        self.notes, self.senders, self.count, self.player = {}, {}, 0, "Stopped"
        self.cardlog = os.path.join(self.dir, "card")
        open(self.cardlog, "w").close()

    def begin(self):
        address = "unix:path=" + self.dir + "/session"
        with open(self.dir + "/session.conf", "w") as f:
            f.write('<busconfig><type>session</type><listen>%s</listen><auth>EXTERNAL</auth><policy context="default"><allow send_destination="*"/>'
                    '<allow receive_sender="*"/><allow own="*"/></policy></busconfig>' % address)
        self.dbus_session = subprocess.Popen(["dbus-daemon", "--config-file", self.dir + "/session.conf", "--nofork", "--print-address=1"],
                                             stdout=subprocess.PIPE, text=True)
        self.dbus_session.stdout.readline()
        self.session = Gio.DBusConnection.new_for_address_sync(
            address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)
        for path, interface in ("/org/freedesktop/Notifications", 0), ("/org/mpris/MediaPlayer2", 1):
            self.session.register_object(path, Gio.DBusNodeInfo.new_for_xml(SHELL).interfaces[interface], self.shell, self.playing, None)
        for name in "org.freedesktop.Notifications", "org.mpris.MediaPlayer2.test":
            self.session.call_sync("org.freedesktop.DBus", "/", "org.freedesktop.DBus", "RequestName", GLib.Variant("(su)", (name, 0)), None, 0, -1, None)
        self.session.signal_subscribe("org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged", "/org/freedesktop/DBus", None,
                                      Gio.DBusSignalFlags.NONE, self.left)
        super().begin()     # the system bus and ModemManager
        os.makedirs(self.dir + "/.local/share")
        plugins = self.dir + "/spa/alsa"
        os.makedirs(plugins)
        os.symlink(self.card, plugins + "/libspa-alsa.so")
        self.launch(*PROGRAMS)
        self.check(lambda: self.profile().startswith("HiFi"), lambda: "profile at the start: " + self.profile())
        self.check(lambda: self.audio("MicState") == 1, lambda: "microphone after the login: %s" % self.audio("MicState"))

    def launch(self, *names):
        for n in names:
            log = open(os.path.join(self.dir, n + ".log"), "a")
            self.running[n] = subprocess.Popen(PROGRAMS[n], stdout=log, stderr=log, env={
                "PATH": os.environ["PATH"], "LANG": "C.UTF-8", "HOME": self.dir, "XDG_RUNTIME_DIR": self.dir, "QT_QPA_PLATFORM": "offscreen",
                "QT_FORCE_STDERR_LOGGING": "1", "DBUS_SYSTEM_BUS_ADDRESS": self.address, "DBUS_SESSION_BUS_ADDRESS": "unix:path=" + self.dir + "/session",
                "SPA_PLUGIN_DIR": self.dir + "/spa:" + LIB + "/spa-0.2", "CARD_LOG": self.cardlog, "WIREPLUMBER_DEBUG": "2,s-device:4,m-modem-manager:4"})
            if n == "pipewire":
                self.wait(lambda: os.path.exists(self.dir + "/pipewire-0"), "PipeWire")
            elif n == "pipewire-pulse":
                self.wait(lambda: os.path.exists(self.dir + "/pulse/native"), "PulseAudio server")
            elif n in NAMES:
                self.wait(lambda: self.on_session("org.freedesktop.DBus", "/", "org.freedesktop.DBus", "NameHasOwner", "(s)", NAMES[n])[0], n)
        pause(0.5)

    def lose(self, name, seconds=0.5, meanwhile=lambda: None):
        """A program crashes, and is started anew as systemd or D-Bus do it."""
        if name == "ModemManager":
            self.restart()
            return
        self.log("     %s killed" % name)
        names = SOUND if name == "pipewire" else [name]
        for n in names:
            p = self.running.pop(n)
            p.kill()
            p.wait()
        for s in ("/pipewire-0", "/pipewire-0.lock", "/pulse/native") if name == "pipewire" else ("/pulse/native",) if name == "pipewire-pulse" else ():
            if os.path.exists(self.dir + s):
                os.unlink(self.dir + s)
        meanwhile()
        pause(seconds)
        self.launch(*names)

    # the session
    def left(self, _c, _sender, _path, _iface, _signal, args):
        """Plasma closes the notification of a call when its program is gone (plasma-workspace 0031). It keeps all others."""
        name, _old, new = args.unpack()
        for n in [n for n, sender in self.senders.items() if sender == name and not new]:
            del self.senders[n]
            if n in self.notes:
                self.log("     gone with its program: " + self.notes.pop(n))

    def shell(self, _c, sender, _path, _iface, method, args, reply):
        args = args.unpack()
        if method == "Notify":
            self.count += 1
            n = args[1] or self.count
            self.notes[n] = args[3]
            if args[6].get("category") in ("x-kde.incoming-call", "call.incoming") or args[6].get("category") == "call" and args[7] == 0:
                self.senders[n] = sender
            self.log("     notification: %s, %s" % (args[3], args[4]))
            reply.return_value(GLib.Variant("(u)", (n,)))
        elif method == "CloseNotification":
            if args[0] in self.notes:
                self.log("     closed: " + self.notes.pop(args[0]))
            self.session.emit_signal(None, "/org/freedesktop/Notifications", "org.freedesktop.Notifications", "NotificationClosed", GLib.Variant("(uu)", (args[0], 3)))
            reply.return_value(None)
        elif method == "GetCapabilities":
            reply.return_value(GLib.Variant("(as)", (["actions", "body", "body-markup", "persistence"],)))
        elif method == "GetServerInformation":
            reply.return_value(GLib.Variant("(ssss)", ("test", "test", "1", "1.2")))
        else:
            self.player = {"Play": "Playing", "Pause": "Paused", "Stop": "Stopped"}[method]
            self.log("     player: " + self.player)
            reply.return_value(None)

    def playing(self, _c, _sender, _path, _iface, name):
        return GLib.Variant("b", True) if name == "CanPause" else GLib.Variant("s", self.player)

    def on_session(self, name, path, iface, method, signature=None, *args):
        result = []
        self.session.call(name, path, iface, method, GLib.Variant(signature, args) if signature else None, None, 0, 10000, None, lambda bus, res: result.append(res))
        while not result:
            GLib.MainContext.default().iteration(True)
        return self.session.call_finish(result[0]).unpack()

    def app(self, method, signature, *args):
        """What the call screen asks the daemons for."""
        part = "DialerUtils" if method.startswith("set") else "CallUtils"
        self.log("     app: %s %s" % (method, args))
        return self.on_session(TEL + part, "/org/kde/telephony/%s/tel/mm" % part, TEL + part, method, signature, *args)

    def tap(self):
        """The speaker button, without waiting for an answer."""
        self.log("     app: speaker")
        self.session.call(TEL + "DialerUtils", "/org/kde/telephony/DialerUtils/tel/mm", TEL + "DialerUtils", "setSpeakerMode", GLib.Variant("(b)", (True,)),
                          None, 0, 10000, None, None)

    def audio(self, name):
        return self.on_session(AUDIO, "/org/mobian_project/CallAudio", "org.freedesktop.DBus.Properties", "Get", "(ss)", AUDIO, name)[0]

    def sinks(self):
        return " ".join(re.findall(r'device\.profile\.name = "([^"]*)"', subprocess.run(
            ["pactl", "-s", "unix:" + self.dir + "/pulse/native", "list", "sinks"], stdout=subprocess.PIPE, text=True, env={
                "PATH": os.environ["PATH"], "HOME": self.dir, "XDG_RUNTIME_DIR": self.dir, "LANG": "C.UTF-8"}).stdout))

    # the card
    def card_says(self, kind):
        with open(self.cardlog) as f:
            return [l[len(kind) + 1:].strip() for l in f if l.startswith(kind + " ")]

    def profile(self):
        return (self.card_says("profile") or ["none"])[-1]

    def muted(self):
        return ([l for l in self.card_says("mute") if l.startswith("[In] Mic")] or ["0"])[-1][-1] == "1"

    # calls
    def path_of(self, state):
        return next(p for p, n in self.paths.items() if self.states.get(n) == state)

    def check(self, cond, text, seconds=8):
        try:
            self.wait(cond, "", seconds)
        except Failed as e:
            raise Failed(text() if "ended" not in str(e) else str(e)) from None

    def state(self, state, seconds=8):
        self.check(lambda: state in self.states.values(), lambda: "no call %s: %s" % (state, self.states), seconds)

    def note(self, title, there=True):
        self.check(lambda: (title in self.notes.values()) == there, lambda: "notification \"%s\" %s: %s" % (title, "missing" if there else "left", list(self.notes.values())))

    def ring(self, number=A):
        c = self.modem.call_in(number[1:])
        self.state("ringing-in")
        self.note("Incoming call")
        return c

    def take(self, c):
        self.app("accept", "(ss)", self.path, self.path_of("ringing-in"))
        self.state("active")
        self.in_call()
        self.note("Incoming call", False)

    def dial(self, number=A):
        before = self.dialled().count(number)
        self.app("dial", "(ss)", self.path, number)
        self.check(lambda: self.dialled().count(number) == before + 1, lambda: "the modem was told: %s" % self.modem.commands)
        c = self.modem.calls[-1]
        c.stat = 3
        self.modem.urc(self.modem.ecpi(c, 2))
        self.state("ringing-out")
        return c

    def answered(self, c):
        self.modem.connect(c)
        self.state("active")
        self.in_call()

    def dialled(self):
        return [m.group(1) for m in (re.match(r"ATD(\+?\d+)", x) for x in self.modem.commands) if m]

    def known(self):
        """The daemon knows of the call: from then on the call screen has its buttons, which hears of the call in the same way."""
        self.check(lambda: self.audio("AudioMode") == 1, lambda: "callaudiod when the call begins: mode %s" % self.audio("AudioMode"))

    def in_call(self, speaker=False):
        self.check(lambda: self.profile().startswith("Voice Call") and ("Speaker" in self.profile()) == speaker,
                   lambda: "profile in the call: " + self.profile())
        self.check(lambda: self.audio("MicState") == 1 and not self.muted(), lambda: "microphone off in the call")
        self.check(lambda: (self.audio("SpeakerState") == 1) == speaker, lambda: "callaudiod in the call: speaker %s" % self.audio("SpeakerState"))
        self.check(lambda: ("Voice Call: %s: sink" % ("Speaker" if speaker else "Earpiece")) in self.sinks(), lambda: "sinks in the call: " + self.sinks())
        pause(0.5)

    def over(self, c):
        """The other side hangs up."""
        self.modem.end(c, 16)

    def hang_up(self):
        self.app("hangUp", "(ss)", self.path, self.path_of("active"))

    def rows(self):
        database = sqlite3.connect("file:%s/.local/share/plasma-dialer/calls.sqlite?mode=ro" % self.dir, uri=True)
        try:
            return database.execute("SELECT communicationWith, direction, duration > 0, state FROM History ORDER BY id").fetchall()
        finally:
            database.close()

    def rest(self, *wanted, again=True):
        """Everything is as before, and the list has these calls: (number, direction, answered)"""
        rows = [(n, d, int(a), TERMINATED) for n, d, a in wanted]
        self.check(lambda: not [s for s in self.states.values() if s != "terminated"], lambda: "calls left: %s" % self.states)
        self.check(lambda: self.profile().startswith("HiFi"), lambda: "profile after the call: " + self.profile())
        self.check(lambda: self.audio("AudioMode") == 0, lambda: "callaudiod after the call: mode %s" % self.audio("AudioMode"))
        self.check(lambda: self.audio("SpeakerState") == 0, lambda: "speaker after the call: %s" % self.audio("SpeakerState"))
        self.check(lambda: self.audio("MicState") == 1 and not self.muted(), lambda: "microphone off after the call")
        self.note("Incoming call", False)
        self.note("Ongoing call", False)
        self.check(lambda: self.rows() == rows, lambda: "list of calls: %s, expected %s" % (self.rows(), rows))
        ended = [n for n, p in self.running.items() if p.poll() is not None]
        if ended:
            raise Failed("ended: %s" % ended)
        if again:
            c = self.dial(B)
            self.answered(c)
            pause(1.1)
            self.over(c)
            self.rest(*wanted, (B, OUT, True), again=False)
            c = self.ring(C)
            self.take(c)
            pause(1.1)
            self.hang_up()
            self.rest(*wanted, (B, OUT, True), (C, IN, True), again=False)

    def close(self):
        for p in self.running.values():
            p.kill()
            p.wait()
        if self.keep:
            os.makedirs(self.keep, exist_ok=True)
            for n in list(PROGRAMS) + ["card"]:
                f = os.path.join(self.dir, n + (".log" if n != "card" else ""))
                if os.path.exists(f):
                    shutil.copy(f, os.path.join(self.keep, self.name + "." + n))
        super().close()
        self.dbus_session.kill()
        self.dbus_session.wait()


# --- scenarios ---

def call_in(p):
    c = p.ring()
    p.take(c)
    pause(1.1)
    p.over(c)
    p.rest((A, IN, True))


def call_out(p):
    c = p.dial()
    p.in_call()
    p.answered(c)
    pause(1.1)
    p.hang_up()
    p.rest((A, OUT, True))


def call_missed(p):
    p.over(p.ring())
    p.note("Missed call")
    p.rest((A, IN, False))


def call_rejected(p):
    p.ring()
    p.app("hangUp", "(ss)", p.path, p.path_of("ringing-in"))
    p.rest((A, IN, False), again=False)
    if "Missed call" in p.notes.values():
        raise Failed("rejected here, and shown as missed")


def call_busy(p):
    p.modem.end(p.dial(), 17)
    p.rest((A, OUT, False))


def music(p, answer=True):
    """What plays is paused while it rings, and goes on after the call, answered or not."""
    p.player = "Playing"
    c = p.ring()
    p.check(lambda: p.player == "Paused", lambda: "player while it rings: " + p.player)
    if answer:
        p.take(c)
        pause(1.1)
        if p.player != "Paused":
            raise Failed("player in the call: " + p.player)
    p.over(c)
    p.check(lambda: p.player == "Playing", lambda: "player after the call: " + p.player)
    p.rest((A, IN, answer), again=False)


def music_not_answered(p):
    music(p, False)


def speaker(p):
    c = p.ring()
    p.take(c)
    p.app("setSpeakerMode", "(b)", True)
    p.in_call(speaker=True)
    pause(1.1)
    p.over(c)
    p.rest((A, IN, True))


def speaker_off_again(p):
    c = p.dial()
    p.in_call()
    p.app("setSpeakerMode", "(b)", True)
    p.in_call(speaker=True)
    p.modem.connect(c)
    p.state("active")
    p.in_call(speaker=True)
    p.app("setSpeakerMode", "(b)", False)
    p.in_call()
    pause(1.1)
    p.hang_up()
    p.rest((A, OUT, True))


def speaker_at_once(p):
    """A tap right after the call begins, while the card changes its profile, or its sinks are not there yet."""
    wanted = []
    for delay in 0, 0.05, 0.1, 0.15, 0.2, 0.3, 0.4:
        c = p.ring()
        p.app("accept", "(ss)", p.path, p.path_of("ringing-in"))
        p.state("active")
        p.known()
        pause(delay)
        p.app("setSpeakerMode", "(b)", True)
        try:
            p.in_call(speaker=True)
        except Failed as e:
            raise Failed("%s s after the call began: %s" % (delay, e)) from None
        pause(1.1)
        p.over(c)
        wanted.append((A, IN, True))
        p.rest(*wanted, again=False)
    p.rest(*wanted)


def speaker_at_once_dialing(p):
    wanted = []
    for delay in 0, 0.05, 0.1, 0.15, 0.2, 0.3, 0.4:
        p.app("dial", "(ss)", p.path, A)
        p.state("dialing")
        p.known()
        pause(delay)
        p.app("setSpeakerMode", "(b)", True)
        try:
            p.in_call(speaker=True)
        except Failed as e:
            raise Failed("%s s after the call began: %s" % (delay, e)) from None
        p.modem.end(p.modem.calls[-1], 16)
        wanted.append((A, OUT, False))
        p.rest(*wanted, again=False)
    p.rest(*wanted)


def buttons_in_next_call(p):
    """Calls follow closely, and the card goes from one profile to the next but one in no time. The speaker and mute buttons work in each."""
    for _ in range(4):
        c = p.dial()
        p.app("setSpeakerMode", "(b)", True)
        p.in_call(speaker=True)
        p.app("setMute", "(b)", True)
        p.check(p.muted, lambda: "not muted")
        p.modem.end(c, 16)
        # so long WirePlumber keeps the profile, the next call comes in this moment
        pause(1)
    p.rest(*[(A, OUT, False)] * 4)


def speaker_without_card(p):
    """A tap while the card is gone, as WirePlumber starts again. At the end of a call such a tap is over as well."""
    c = p.ring()
    p.take(c)
    p.lose("wireplumber", meanwhile=lambda: (pause(0.3), p.tap()))
    p.in_call(speaker=True)
    pause(1.1)
    p.lose("wireplumber", meanwhile=lambda: (pause(0.3), p.tap(), p.over(c), pause(0.3)))
    p.rest((A, IN, True))


def mute(p):
    """Muted in a call: for this call only."""
    c = p.ring()
    p.take(c)
    p.app("setMute", "(b)", True)
    p.check(lambda: p.muted() and p.audio("MicState") == 0, lambda: "not muted: card %s, callaudiod %s" % (p.muted(), p.audio("MicState")))
    pause(2.5)
    if not p.muted():
        raise Failed("the microphone came back on by itself")
    p.over(c)
    p.rest((A, IN, True))


def missed_after_crash(p):
    """The telephony daemon crashes while it rings, and nobody answers."""
    c = p.ring()
    p.lose("kde-telephony-daemon")
    p.note("Incoming call")
    p.over(c)
    p.note("Missed call")
    p.rest((A, IN, False))


def ends_without_daemon(p):
    """The call ends before the telephony daemon is back. Nobody writes the call to the list."""
    c = p.ring()
    p.take(c)
    p.lose("kde-telephony-daemon", meanwhile=lambda: p.over(c))
    p.rest()


SCENARIOS = {f.__name__: f for f in (call_in, call_out, call_missed, call_rejected, call_busy, music, music_not_answered, speaker, speaker_off_again, speaker_at_once,
                                     speaker_at_once_dialing, buttons_in_next_call, speaker_without_card, mute,
                                     missed_after_crash, ends_without_daemon)}


def loss(program, stage):
    def scenario(p):
        if stage == "rest":
            p.lose(program)
            p.rest()
            return
        if stage == "ringing":
            c = p.ring()
            p.lose(program)
            p.note("Incoming call")
            p.take(c)
        else:
            c = p.dial() if stage == "dialing" else p.ring()
            if stage == "call":
                p.take(c)
            p.lose(program)
            if stage == "dialing":
                if p.dialled().count(A) > 1:
                    raise Failed("dialled again: %s" % p.modem.commands)
                p.answered(c)
        p.state("active")
        p.in_call()
        for on in True, False:      # the button still works
            p.app("setSpeakerMode", "(b)", on)
            p.in_call(speaker=on)
        pause(1.1)
        p.over(c)
        p.rest((A, OUT if stage == "dialing" else IN, True))
    scenario.__doc__ = "%s is lost: %s" % (program, stage)
    return scenario


for _program in ["ModemManager", "pipewire", "wireplumber", "pipewire-pulse", "callaudiod", "kde-telephony-daemon", "modem-daemon"]:
    for _stage in "rest", "ringing", "dialing", "call":
        SCENARIOS["loss_%s_%s" % (_program, _stage)] = loss(_program, _stage)


# Errors that are known and open: shown, and no reason to stop a change. An entry goes with the correction.
KNOWN = {}


def one(build, name, verbose, keep, good, card):
    Phone.card = card
    p, error = Phone(build, name, verbose, keep), None
    try:
        p.begin()
        SCENARIOS[name](p)
    except (Failed, GLib.Error, StopIteration, OSError, sqlite3.Error) as e:
        error = "%s%s" % ("" if isinstance(e, Failed) else type(e).__name__ + ": ", e)
        p.log("     FAILED " + error)
    finally:
        if not error and not good:
            p.keep = None
        p.close()
    return error


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("build")
    a.add_argument("card")
    a.add_argument("-v", action="store_true", help="show what happens")
    a.add_argument("-j", type=int, default=8, help="scenarios at the same time (default 8)")
    a.add_argument("--keep", help="write the logs of every scenario to this directory")
    a.add_argument("--keep-failed", metavar="DIR", help="the same, only of those that fail")
    a.add_argument("--base", help="tree of tuxling-base")
    a.add_argument("scenario", nargs="*")
    a = a.parse_args()
    if a.base:      # the container is thrown away
        for d in "common", "devices/lisbon":
            shutil.copytree(os.path.join(a.base, d, "files/usr/share/wireplumber"), "/usr/share/wireplumber", dirs_exist_ok=True)
    names, failed, start = a.scenario or list(SCENARIOS), 0, time.monotonic()
    with concurrent.futures.ProcessPoolExecutor(a.j, max_tasks_per_child=1) as pool:
        jobs = [pool.submit(one, os.path.abspath(a.build), n, a.v, a.keep or a.keep_failed, bool(a.keep), os.path.abspath(a.card)) for n in names]
        for name, job in zip(names, jobs):
            error = job.result()
            failed += bool(error) and name not in KNOWN
            print("%-6s %s%s" % ("ok" if not error else "known" if name in KNOWN else "FAILED", name, ": %s" % error if error else
                                 " (listed as known: take it out)" if name in KNOWN else ""), flush=True)
    print("%d of %d failed, %.0f s" % (failed, len(names), time.monotonic() - start))
    return 1 if failed else 0


if __name__ == "__main__":
    signal.signal(signal.SIGINT, signal.SIG_DFL)
    sys.exit(main())
