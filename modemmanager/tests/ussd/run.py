#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests for codes from the dial pad (USSD, service codes) with the plugin mtk-eccci and a simulated modem.

usage: run.py <build directory of ../calls/build.sh> [-v] [-j N] [--keep DIR] [scenario...]

Uses the simulated modem and the test bench of ../calls/run.py; see there. The replies to *#43#, *#21#, *#31# and *100#
have the form recorded on the device. Changes (*43#, #43#), questions of the network, errors and barring are assumed
from 3GPP TS 27.007. All numbers and texts are invented.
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
Failed, pause, A = calls.Failed, calls.pause, calls.A
USSD = calls.MM + ".Modem.Modem3gpp.Ussd"
IDLE, ACTIVE, QUESTION = 1, 2, 3
CLASSES = [1, 2, 4, 8, 16, 32, 64, 128]


def per_class(form):
    return ("\r\n\r\n".join(form % c for c in CLASSES)).encode()


class Modem(calls.Modem):
    """Service codes and USSD as on the device: the code has to be readable, AT+CUSD refuses all service codes."""

    def __init__(self, tag, log):
        super().__init__(tag, log)
        self.service_replies = {
            "*#43#": per_class("+CCWA: 0, %d"),
            "*#21#": per_class('+CCFC: 0, %d,"", 129'),
            "*#31#": b"+CLIR: 0, 4",
            "*#30#": b"+CLIP: 0, 1",
        }
        self.error = None       # final result of the next service code
        self.delay = 0.3        # until the reply to a service code
        self.answers = []       # +CUSD after each AT+ECUSD=2,1, bytes

    def raw(self, ch, data):
        self.log("%s <= %r" % (ch, data))
        self.conns[ch].get_output_stream().write_all(data, None)

    def urc_channel(self):
        return "2" if self.primary == "1" else "1"

    def cusd(self, data, parts=1):
        data = b"\r\n+CUSD: " + data + b"\r\n"
        n = len(data) // parts + 1
        for i in range(0, len(data), n):
            self.raw(self.urc_channel(), data[i:i + n])
            pause(0.05)

    def command(self, ch, line):
        m = re.fullmatch(r'AT\+ECUSD=1,1,"(.*)"', line)
        if m:
            self.log("%s -> %s" % (ch, line))
            self.commands.append(line)
            body = self.service_replies.get(m.group(1), b"")

            def reply():
                self.raw(ch, (b"\r\n" + body + b"\r\n" if body else b"") + b"\r\n" + (self.error or b"OK") + b"\r\n")
                return False
            GLib.timeout_add(int(self.delay * 1000), reply)
            return
        super().command(ch, line)
        if line.startswith("AT+CUSD=1,"):
            self.cusd(b"4")
        elif line.startswith("AT+ECUSD=2,1,") and self.answers:
            data = self.answers.pop(0)
            GLib.timeout_add(300, lambda: self.cusd(data) and False)


calls.Modem = Modem     # Bench creates it


class Bench(calls.Bench):
    def ussd(self, method, *args):
        """Asynchronous; the result is a list that gets the text, or the error as a tuple."""
        result = []

        def done(bus, res):
            try:
                reply = bus.call_finish(res).unpack()
                result.append(reply[0] if reply else "")
            except GLib.Error as e:
                result.append(("error", re.sub(r"^GDBus.Error:", "", e.message)))
            self.log("     %s: %r" % (method, result[0]))
        self.log("     %s %s ..." % (method, args))
        self.bus.call(calls.MM, self.path, USSD, method,
                      GLib.Variant("(%s)" % ("s" * len(args)), args) if args else None, None, 0, 100000, None, done)
        return result

    def result(self, request, seconds=5):
        self.wait(lambda: request, "result", seconds)
        return request[0]

    def ask(self, code, text, method="Initiate"):
        got = self.result(self.ussd(method, code))
        if got != text:
            raise Failed("%s: expected %r, got %r" % (code, text, got))

    def refused(self, request, pattern):
        got = self.result(request)
        if not isinstance(got, tuple) or not re.search(pattern, got[1]):
            raise Failed("expected an error like %r, got %r" % (pattern, got))

    def state(self, value):
        self.wait(lambda: self.prop(self.path, USSD, "State") == value, "USSD state %d" % value, 2)

    def quiet(self):
        """No call came out of it."""
        if self.events or self.states:
            raise Failed("calls: %s %s" % (self.events, self.states))


# service codes

def service_queries(b):
    b.ask("*#43#", "Call waiting: disabled")
    b.ask("*#21#", "Call forwarding, all calls: disabled")
    b.ask("*#31#", "Own number: shown")
    b.modem.service_replies["*#43#"] = b"+CCWA: 1, 1\r\n\r\n+CCWA: 1, 2\r\n\r\n+CCWA: 0, 4"
    b.ask("*#43#", "Call waiting: enabled (voice, data)")
    b.modem.service_replies["*#61#"] = (b'+CCFC: 1, 1,"4930123499", 145,,,20\r\n\r\n+CCFC: 1, 4,"4930123499", 145,,,20'
                                        b'\r\n\r\n+CCFC: 1, 2,"030123498", 129,,,5\r\n\r\n+CCFC: 0, 8,"", 129')
    b.ask("*#61#", "Call forwarding when not answered: enabled (voice, fax) to +4930123499 after 20 s\n"
                   "Call forwarding when not answered: enabled (data) to 030123498 after 5 s")
    b.modem.service_replies["*#33#"] = b"+CLCK: 0, 1"
    b.ask("*#33#", "Barring of outgoing calls: disabled")
    b.modem.service_replies["*#31#"] = b"+CLIR: 0, 1"
    b.ask("*#31#", "Own number: always hidden")
    b.ask("*#62#", "Call forwarding when not reachable: no information")
    b.state(IDLE)
    b.quiet()


def service_changes(b):
    b.ask("*43#", "Call waiting: enabled")
    b.ask("#43#", "Call waiting: disabled")
    b.ask("**21*030123498#", "Call forwarding, all calls: registered")
    b.ask("##002#", "Call forwarding, all kinds: erased")
    b.ask("**61*030123498*11*20#", "Call forwarding when not answered: registered")
    b.modem.service_replies["*43*11#"] = b"+CCWA: 0, 1"
    b.ask("*43*11#", "Call waiting: disabled")          # not what was asked for: the reply counts
    b.ask("**03*330*1111*2222*2222#", "Barring password: changed")
    b.ask("#31#", "Own number: shown")
    if not b.sent("+CLIR=2"):
        raise Failed("no AT+CLIR=2")


def service_caller_number(b):
    """The reply looks like the +CLIP of an incoming call, for which a call was created."""
    b.ask("*#30#", "Number of the caller: enabled")
    pause(2.5)
    b.quiet()
    b.modem.call_in(A)
    b.expect(call1="ringing-in")


def service_errors(b):
    b.modem.error = b"+CME ERROR: 836"
    b.refused(b.ussd("Initiate", "*#43#"), "Call waiting: refused by the network or the modem .*836")
    b.modem.error = b"+CME ERROR: 16"
    b.refused(b.ussd("Initiate", "*33*1111#"), "Barring of outgoing calls: wrong password")
    b.modem.error = b"+CME ERROR: 30"
    b.refused(b.ussd("Initiate", "*#43#"), "Call waiting: No network service")
    b.modem.error = b"ERROR"
    b.refused(b.ussd("Initiate", "*#43#"), "Call waiting: refused")
    b.modem.error = None
    b.state(IDLE)
    b.ask("*#43#", "Call waiting: disabled")


def service_incoming_call(b):
    """A call comes, is answered and hung up while the modem works on the code."""
    b.modem.delay = 3
    r = b.ussd("Initiate", "*#43#")
    pause(0.2)
    b.modem.call_in(A)
    b.expect(call1="ringing-in")
    b.call("call1", "Accept")
    b.expect(call1="active")
    b.call("call1", "Hangup")
    b.expect(2)
    if r:
        raise Failed("the reply came too early for this test")
    if b.result(r) != "Call waiting: disabled":
        raise Failed("wrong result %r" % (r[0],))
    b.steady(3)


def service_during_call(b):
    b.modem.call_in(A)
    b.expect(call1="ringing-in")
    b.call("call1", "Accept")
    b.expect(call1="active")
    b.modem.service_replies["*#43#"] = b"+CCWA: 1, 1"
    b.ask("*#43#", "Call waiting: enabled (voice)")
    b.steady(call1="active")


def meanwhile(b, delay=5):
    """The modem works on a code until this is called: the result must be that of the code, not of a call."""
    b.modem.delay = delay
    r = b.ussd("Initiate", "*#43#")
    pause(0.2)

    def finished():
        if r:
            raise Failed("the result came too early: %r" % (r[0],))
        if b.result(r, delay + 2) != "Call waiting: disabled":
            raise Failed("wrong result %r" % (r[0],))
        b.modem.delay = 0.3
        b.ask("*#31#", "Own number: shown")     # the channel is in step
    return finished


def two(b):
    c1 = calls.talking(b)
    c2 = b.modem.call_in(A)
    b.expect(call1="active", call2="waiting")
    return c1, c2


def service_two_calls(b):
    """A second call comes, is accepted, swapped and hung up while the modem works on the code."""
    calls.talking(b)
    finished = meanwhile(b, 7)
    b.modem.call_in(A)
    b.expect(call1="active", call2="waiting")
    b.voice("HoldAndAccept")
    b.expect(call1="held", call2="active")
    pause(0.7)
    b.voice("HoldAndAccept")
    b.expect(call1="active", call2="held")
    pause(0.7)
    b.call("call2", "Hangup")
    b.expect(call1="active")
    pause(0.7)
    b.modem.call_in(A)
    b.expect(call1="active", call3="waiting")
    b.call("call3", "Hangup")
    b.expect(call1="active")
    finished()
    b.steady(call1="active")
    if any("%s -> AT+CHLD" % b.modem.urc_channel() in x for x in b.lines):
        raise Failed("command for the calls on the channel of the code")


def service_two_calls_first_ends(b):
    """NO CARRIER, RING and +CLIP on the channel of the code; the second call goes on ringing and is answered."""
    c1, _ = two(b)
    finished = meanwhile(b)
    b.modem.end(c1, 16)
    b.expect(call2="ringing-in")
    b.voice("HoldAndAccept")
    b.expect(call2="active")
    finished()
    b.steady(call2="active")


def service_two_calls_end_in_one_piece(b):
    """NO CARRIER read together with the progress report behind it."""
    c1, _ = two(b)
    b.voice("HoldAndAccept")
    b.expect(call1="held", call2="active")
    finished = meanwhile(b)
    b.modem.calls.remove(c1)
    b.modem.urc(b.modem.ecpi(c1, 1, 16), "NO CARRIER", b.modem.ecpi(c1, 133, 16))
    b.expect(call2="active")
    finished()
    b.steady(call2="active")


def service_caller_gives_up(b):
    """NO CARRIER while a call only rings: ModemManager listens for it only after the answer."""
    finished = meanwhile(b, 3)
    c = b.modem.call_in(A)
    b.expect(call1="ringing-in")
    b.modem.end(c, 16)
    b.expect()
    finished()


def service_cancel(b):
    b.modem.delay = 1.5
    r = b.ussd("Initiate", "*#43#")
    pause(0.2)
    b.refused(b.ussd("Initiate", "*#21#"), "already active")
    b.result(b.ussd("Cancel"))
    b.refused(r, "Cancelled")
    b.state(IDLE)
    b.refused(b.ussd("Initiate", "*#21#"), "still busy")
    pause(1.6)
    b.ask("*#21#", "Call forwarding, all calls: disabled")


def service_message(b):
    """A message that comes meanwhile is acknowledged on the free channel."""
    b.modem.delay = 2
    r = b.ussd("Initiate", "*#43#")
    pause(0.2)
    b.modem.raw(b.modem.urc_channel(), b"\r\n+CMT: ,29\r\n07919430123254F6040B919430123243F1000062215221000000"
                                       b"05E8329BFD06\r\n")
    b.wait(lambda: any("+CNMA" in c for c in b.modem.commands), "acknowledgement", 1)
    if r:
        raise Failed("the reply came too early for this test")
    b.result(r)


def service_local(b):
    b.refused(b.ussd("Initiate", "**04*1111*2222*2222#"), "not for the network")
    b.refused(b.ussd("Initiate", "**05*11112222*1111*1111#"), "not for the network")
    if any("CUSD" in c for c in b.modem.commands):
        raise Failed("sent: %s" % b.modem.commands)
    b.state(IDLE)


# USSD

def ussd_answer(b):
    """The network ends the session with the answer: status 2 with a text."""
    b.modem.answers = [b'2, "Ihr Guthaben betr\xe4gt 1,23 \x80", 15', b'0, "12345678", 15']
    b.ask("*100#", "Ihr Guthaben betr\u00e4gt 1,23 \u20ac")
    b.ask("*101#", "12345678")      # digits are not hexadecimal data
    b.state(IDLE)
    if not b.sent('+ECUSD=2,1,"*100#",15'):
        raise Failed("sent: %s" % b.modem.commands)


def ussd_ucs2(b):
    text = "\u0141\u00f3d\u017a \u20ac \u00e4"
    b.modem.answers = [b'2, "' + text.encode("utf-16-be").hex().upper().encode() + b'", 72',
                       b'0, "6465' + "\u00fc".encode("utf-16-be").hex().encode() + b'", 17', b'0, "de\rJa", 16']
    b.ask("*100#", text)
    b.ask("*100#", "\u00fc")
    b.ask("*100#", "Ja")


def ussd_menu(b):
    b.modem.answers = [b'1, "Men\xfc \"Tarif\"\n1 Guthaben\r\n2 Ende\n", 15', b'1, "Wirklich?", 15', b'2, "Fertig", 15']
    b.ask("*100#", 'Men\u00fc "Tarif"\n1 Guthaben\n2 Ende')
    b.state(QUESTION)
    b.refused(b.ussd("Initiate", "*100#"), "already active")
    b.ask("1", "Wirklich?", "Respond")
    b.state(QUESTION)
    b.ask("*#43#", "Fertig", "Respond")     # inside a session a reply, not a service code
    b.state(IDLE)
    if not b.sent('+ECUSD=2,1,"*#43#",15'):
        raise Failed("sent: %s" % b.modem.commands)
    b.refused(b.ussd("Respond", "1"), "no active session")


def ussd_cancel_question(b):
    b.modem.answers = [b'1, "Weiter?", 15', b'0, "neu", 15']
    b.ask("*100#", "Weiter?")
    b.state(QUESTION)
    b.result(b.ussd("Cancel"))
    b.state(IDLE)
    if not b.sent("+ECUSD=2,2"):
        raise Failed("no AT+ECUSD=2,2")
    r = b.ussd("Initiate", "*100#")
    if b.result(r) != "neu":
        raise Failed("got %r" % (r[0],))


def ussd_cancel_waiting(b):
    r = b.ussd("Initiate", "*100#")
    pause(0.3)
    b.state(ACTIVE)
    b.result(b.ussd("Cancel"))
    b.refused(r, "Cancelled")
    b.state(IDLE)
    b.modem.cusd(b"2")                      # the end of that session, late
    b.modem.answers = [b'0, "neu", 15']
    b.ask("*100#", "neu")


def ussd_late_end(b):
    """The end of a cancelled session arrives before the modem has taken the next code."""
    b.modem.hold = {"+ECUSD=2,1"}
    r = b.ussd("Initiate", "*100#")
    pause(0.2)
    b.modem.cusd(b"2")
    pause(0.2)
    b.modem.release()
    pause(0.2)
    b.modem.cusd(b'2, "Text", 15')
    if b.result(r) != "Text":
        raise Failed("got %r" % (r[0],))


def ussd_errors(b):
    for answer, pattern in ((b"4", "does not support"), (b"2", "without an answer"), (b"5", "No answer"),
                            (b"3", "did not answer")):
        b.modem.answers = [answer]
        b.refused(b.ussd("Initiate", "*100#"), pattern)
        b.state(IDLE)
    b.modem.fail = {'+ECUSD=2,1,"*100#",15': "+CME ERROR: 30"}
    b.refused(b.ussd("Initiate", "*100#"), "USSD: No network service")
    b.refused(b.ussd("Initiate", "*1\u00e4#"), "cannot be sent")
    b.refused(b.ussd("Initiate", " "), "cannot be sent")
    b.state(IDLE)


def ussd_no_answer(b):
    r = b.ussd("Initiate", "*100#")
    if b.result(r, 65)[0] != "error" or "No answer from the network" not in r[0][1]:
        raise Failed("got %r" % (r[0],))
    b.state(IDLE)
    if not b.sent("+ECUSD=2,2"):
        raise Failed("no AT+ECUSD=2,2")


def ussd_from_network(b):
    b.modem.cusd(b'0, "Hinweis", 15')
    b.wait(lambda: b.prop(b.path, USSD, "NetworkNotification") == "Hinweis", "notification", 2)
    b.state(IDLE)
    b.modem.cusd(b'1, "Frage?", 15')
    b.wait(lambda: b.prop(b.path, USSD, "NetworkRequest") == "Frage?", "request", 2)
    b.state(QUESTION)
    b.modem.answers = [b'0, "Danke", 15']
    b.ask("1", "Danke", "Respond")
    b.state(IDLE)


def ussd_in_pieces(b):
    r = b.ussd("Initiate", "*100#")
    pause(0.2)
    b.modem.cusd(b'2, "' + b"Zeile eins\nZeile \"zwei\"\r\n" * 6 + b'Ende", 15', parts=4)
    if b.result(r) != ('Zeile eins\nZeile "zwei"\n' * 6 + "Ende"):
        raise Failed("got %r" % (r[0],))


def ussd_disable(b):
    r = b.ussd("Initiate", "*100#")
    pause(0.3)
    b.request(b.path, calls.MM + ".Modem", "Enable", GLib.Variant("(b)", (False,)))
    b.refused(r, "switched off")


def run_one(build, name, verbose, keep):
    b = Bench(build, name, verbose, keep)
    error = None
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
    p.add_argument("-j", type=int, default=8, help="scenarios at the same time (default 8)")
    p.add_argument("--keep", help="write AT traffic (.at) and log (.mm) of every scenario to this directory")
    p.add_argument("scenario", nargs="*")
    a = p.parse_args()
    names = a.scenario or [n for n in globals() if re.match("(service|ussd)_", n)]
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
