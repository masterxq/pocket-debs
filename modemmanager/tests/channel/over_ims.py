# SPDX-License-Identifier: GPL-2.0-or-later
"""Calls over IMS: scenarios for run.py, which has the modem, the stand-in for imsd and the real one.

Everything about a call is seen on D-Bus (one object, its states in order), at the modem (what was dialled, by which way) and
at the service. The numbers are invented; the emergency numbers go to the simulated modem only."""

import time

import __main__ as base
from __main__ import MM, Failed, GLib, Service, calls, os, pause

A, A_HOME, A_LONG, B = "+4930123401", "030123401", "004930123401", "+4930123402"
SCENARIOS = {}


def scenario(f):
    SCENARIOS[f.__name__] = f
    return f


class Caller(Service):
    """A service with the extension for calls."""

    level = {"calls": 1}

    def __init__(self, b, slot=1, **kw):
        super().__init__(b, slot, hello=False, **kw)
        self.count = 0
        self.send("hello", 0, **self.level)

    def ready(self, on=True):
        self.send("calls", self.now["generation"], ready="yes" if on else "no")

    def word(self, call, state, **fields):
        self.send("call", self.now["generation"], call=call, state=state, **fields)

    def ended(self, call, reason, retry="no"):
        self.word(call, "ended", reason=reason, retry=retry)

    def dialled(self, count=1):
        self.b.wait(lambda: len(self.all("dial")) >= count, "dial %d" % count, 3)
        return self.all("dial")[-1]["call"]

    def ring(self, number=A, leg="no"):
        self.count += 1
        n = "n%d" % self.count
        self.word(n, "incoming", leg=leg, **({"number": number} if number else {}))
        return n

    def told(self, kind, call, **fields):
        self.b.wait(lambda: any(m["call"] == call and all(m.get(k) == v for k, v in fields.items()) for m in self.all(kind)), "%s of %s %s" % (kind, call, fields), 3)


def line(b, slot=1, kind=Caller):
    """Registered, and calls can be made."""
    b.desire(True, slot)
    b.wait(lambda: os.path.exists("%s/sim%d" % (b.channel, slot)), "socket")
    s = kind(b, slot)
    b.services.append(s)
    s.session()
    s.status("yes", "yes", until=int(time.clock_gettime(time.CLOCK_BOOTTIME) * 1000) + 600000)
    if s.level:
        b.shows("yes", "none", slot)            # not yet
        s.ready()
        b.shows("yes", "none", slot, voice="yes")
    b.use(slot)
    b.modem.commands.clear()
    return s


def dialled(b):
    """What was dialled at the modem."""
    return [c[3:].rstrip(";") for c in b.modem.commands if c.startswith("ATD")]


def told_modem(b, *commands):
    """All commands about calls the modem got, in order."""
    got = [c for c in b.modem.commands if calls.re.match(r"AT(A$|D|H|\+CHLD|\+CHUP|\+EAIC|\+VTS)", c)]
    b.is_true(got == list(commands), "commands %s, expected %s" % (got, list(commands)))


def sequence(b, *states):
    """The states of the first call, and that there is no other."""
    got = [e.split(" ", 1)[1] for e in b.events]
    got = [e.split(" -> ")[1].split(" ")[0] if " -> " in e else e for e in got if not e.startswith("added: unknown")]
    b.is_true(set(b.states) == {"call1"}, "calls: %s" % b.states)
    b.is_true(got == list(states), "states %s, expected %s" % (got, list(states)))


def announce(b, number, stat=4):
    """The modem has a call from the network: None when it is refused, as it has to do before it rings."""
    m = b.modem
    c, before = m.add(True, number.lstrip("+"), stat), len(m.commands)
    m.urc('+EAIC: %d,"%s",145,0,%d,,,0' % (c.idx, c.number, c.idx))
    b.wait(lambda: [x for x in m.commands[before:] if x.startswith("AT+EAIC=") and x.split("=")[1][2:].startswith("%d," % c.idx)], "an answer for the call")
    if any(x.startswith("AT+EAIC=1") for x in m.commands[before:]):
        m.calls.remove(c)
        m.urc(m.ecpi(c, 133, 21))
        return None
    m.ring(c)
    m.urc(m.ecpi(c, 0), m.ecpi(c, 4))
    return c


def error(b, r, pattern):
    b.wait(lambda: r, "answer")
    b.is_true(calls.re.search(pattern, r[0]), "answer: %s" % r[0])


@scenario
def calls_out(b):
    """The modem lists no call all the time, and says things that are not about this one."""
    s = line(b)
    r = b.dial(A)
    n = s.dialled()
    b.expect(call1="dialing")
    b.is_true(s.all("dial")[0]["number"] == A and not r, "dial: %s, Start %s" % (s.all("dial"), r))
    s.word(n, "dialing")
    b.done(r)
    b.modem.send(b.modem.primary, "\r\nNO CARRIER\r\n")
    b.modem.urc("NO CARRIER")
    b.steady(call1="dialing")
    b.is_true("AT+CLCC" in b.modem.commands, "the test wants the calls of the modem to be read")
    s.word(n, "ringing")
    b.steady(call1="ringing-out")
    s.word(n, "active")
    b.steady(call1="active")
    s.ended(n, "remote-hangup")
    b.steady(1)
    sequence(b, "dialing", "ringing-out", "active", "terminated")
    told_modem(b)
    b.is_true("terminated -> " not in " ".join(b.events) and b.events[-1].endswith("(terminated)"), "reason: %s" % b.events[-1])


@scenario
def calls_out_ends(b):
    """Hung up here in each state, refused, unreachable."""
    s = line(b)
    for i, state in enumerate((None, "dialing", "ringing", "active"), 1):
        r = b.dial(A)
        n = s.dialled(i)
        for w in ("dialing", "ringing", "active")[:i - 1]:
            s.word(n, w)
        b.expect(**{"call%d" % i: {None: "dialing", "ringing": "ringing-out"}.get(state, state)})
        h = b.call("call%d" % i, "Hangup")
        s.told("hangup", n)
        pause(0.2)
        b.is_true(not h, "did not wait for the service")
        # also when it says that the call could go another way: nobody wants it any more
        s.ended(n, "local-hangup" if state else "error", "no" if state else "cs")
        b.done(h)
        b.expect()
    for i, (reason, want) in enumerate((("refused", "refused-or-busy"), ("unreachable", "error"), ("error", "error")), 5):
        b.dial(A)
        n = s.dialled(i)
        s.word(n, "dialing")
        s.ended(n, reason)
        b.expect()
        b.is_true(b.events[-1].endswith("(%s)" % want), "reason: %s" % b.events[-1])
    told_modem(b)


@scenario
def calls_in(b):
    s = line(b)
    n = s.ring()
    b.steady(call1="ringing-in")
    r = b.call("call1", "Accept")
    s.told("accept", n)
    b.steady(0.5, call1="ringing-in")
    s.word(n, "active")
    b.done(r)
    b.steady(call1="active")
    r = b.call("call1", "Hangup")
    s.told("hangup", n)
    s.ended(n, "local-hangup")
    b.done(r)
    b.steady(1)
    sequence(b, "added: ringing-in", "active", "terminated")
    told_modem(b)


@scenario
def calls_in_given_up(b):
    """The caller hangs up; the next call of the same one, circuit switched, is a new one."""
    s = line(b)
    n = s.ring()
    b.expect(call1="ringing-in")
    s.ended(n, "remote-hangup")
    b.expect()
    b.is_true(announce(b, A_HOME), "refused")
    b.steady(call2="ringing-in")


@scenario
def calls_in_refused(b):
    """... and is not offered once more when the network tries the other way."""
    s = line(b)
    n = s.ring()
    b.expect(call1="ringing-in")
    r = b.call("call1", "Hangup")
    s.told("hangup", n)
    s.ended(n, "local-hangup")
    b.done(r)
    b.is_true(not announce(b, A_HOME), "not refused")
    b.steady(3)
    sequence(b, "added: ringing-in", "terminated")
    b.is_true(announce(b, B), "somebody else was refused")
    b.steady(1, call2="ringing-in")


def second_way(b, s, number=A_HOME, seconds=3):
    """The service cannot take the call; the network tries again some seconds later."""
    n = s.ring()
    b.expect(call1="ringing-in")
    s.ended(n, "media-failed", "cs")
    b.steady(seconds, call1="ringing-in")
    return announce(b, number)


@scenario
def calls_second_way(b):
    s = line(b)
    c = second_way(b, s, seconds=5)
    b.steady(call1="ringing-in")
    r = b.call("call1", "Accept")
    b.done(r)
    b.steady(call1="active")
    b.modem.end(c, 16)
    b.expect()
    sequence(b, "added: ringing-in", "active", "terminated")
    told_modem(b, "AT+EAIC=0,1,1", "ATA")


@scenario
def calls_second_way_without_reports(b):
    """The modem does not say that it has the call: it is found in its list."""
    s = line(b)
    n = s.ring()
    b.expect(call1="ringing-in")
    s.ended(n, "media-failed", "cs")
    c = b.modem.add(True, A_LONG[2:], 4)
    b.modem.urc("+CRING: VOICE")
    b.steady(call1="ringing-in")
    b.modem.calls.remove(c)
    b.modem.urc("NO CARRIER")
    b.expect(5)
    sequence(b, "added: ringing-in", "terminated")


@scenario
def calls_second_way_accepted(b):
    """Accepted before the service has to give up: the call that comes then is accepted at once."""
    s = line(b)
    n = s.ring()
    b.expect(call1="ringing-in")
    r = b.call("call1", "Accept")
    s.told("accept", n)
    s.ended(n, "media-failed", "cs")
    b.steady(2, call1="ringing-in")
    b.is_true(not r, "Accept: %s" % r)
    announce(b, A)
    b.done(r)
    b.steady(call1="active")
    sequence(b, "added: ringing-in", "active")
    told_modem(b, "AT+EAIC=0,1,1", "ATA")


@scenario
def calls_second_way_while_it_rings(b):
    """Both at the same time: one call, the modem's."""
    s = line(b)
    n = s.ring()
    b.expect(call1="ringing-in")
    announce(b, A)
    s.told("hangup", n, reason="other-way")
    s.ended(n, "error", "cs")
    b.steady(call1="ringing-in")
    b.done(b.call("call1", "Accept"))
    b.steady(call1="active")
    sequence(b, "added: ringing-in", "active")
    told_modem(b, "AT+EAIC=0,1,1", "ATA")


@scenario
def calls_second_way_first(b):
    """The other way round."""
    s = line(b)
    announce(b, A_HOME)
    b.expect(call1="ringing-in")
    n = s.ring()
    s.told("hangup", n, reason="other-way")
    b.steady(call1="ringing-in")
    sequence(b, "added: ringing-in")


@scenario
def calls_second_way_never(b):
    s = line(b)
    n = s.ring()
    b.expect(call1="ringing-in")
    s.ended(n, "media-failed", "cs")
    b.steady(10, call1="ringing-in")
    b.expect(4)
    sequence(b, "added: ringing-in", "terminated")
    # in the time a new attempt over IMS is the same call, too
    n = s.ring()
    b.expect(call2="ringing-in")
    s.ended(n, "media-failed", "cs")
    n = s.ring(A_LONG[2:])
    b.steady(1, call2="ringing-in")
    r = b.call("call2", "Accept")
    s.told("accept", n)
    s.word(n, "active")
    b.done(r)
    b.expect(call2="active")


@scenario
def calls_no_number(b):
    """A caller who withholds the number."""
    s = line(b)
    n = s.ring("")
    b.expect(call1="ringing-in")
    s.ended(n, "media-failed", "cs")
    c = b.modem.add(True, "", 4)
    b.modem.urc('+EAIC: %d,"",128,0,%d,,,0' % (c.idx, c.idx))
    pause(0.1)
    b.modem.urc(b.modem.ecpi(c, 0))
    b.steady(call1="ringing-in")
    sequence(b, "added: ringing-in")


@scenario
def calls_way_back(b):
    """The network has no such call over IMS: dialled once at the modem, by the same object."""
    s = line(b)
    r = b.dial(A)
    n = s.dialled()
    s.word(n, "dialing")
    b.done(r)
    s.ended(n, "error", "cs")
    b.wait(lambda: dialled(b), "ATD")
    b.steady(call1="dialing")
    b.modem.connect(b.modem.calls[0])
    b.steady(call1="active")
    r = b.call("call1", "Hangup")
    b.done(r)
    sequence(b, "dialing", "active", "terminated")
    told_modem(b, "ATD%s;" % A, "AT+CHLD=11")
    # before a word was said
    b.modem.commands.clear()
    r = b.dial(B)
    n = s.dialled(2)
    s.ended(n, "error", "cs")
    b.done(r)
    b.expect(call2="dialing")
    b.is_true(dialled(b) == [B], "dialled %s" % dialled(b))
    b.modem.end(b.modem.calls[0], 17)
    b.expect()


@scenario
def calls_way_back_refused(b):
    """The modem cannot make it either."""
    s = line(b)
    b.modem.fail["D%s;" % A] = "+CME ERROR: 30"
    r = b.dial(A)
    s.ended(s.dialled(), "error", "cs")
    error(b, r, "(?i)network|service|30")
    b.expect()
    r = b.dial(A)
    n = s.dialled(2)
    s.word(n, "dialing")
    b.done(r)
    s.ended(n, "error", "cs")
    b.steady(1)


@scenario
def calls_silent_service(b):
    """No word for 5 s: the channel is closed, the call goes the other way; what comes later is too late."""
    s = line(b)
    start = time.monotonic()
    r = b.dial(A)
    n = s.dialled()
    b.wait(lambda: dialled(b), "ATD", 8)
    b.is_true(4.8 < time.monotonic() - start < 6.5, "after %.1f s" % (time.monotonic() - start))
    b.is_true(not s.open, "channel still open")
    s.word(n, "dialing")
    b.done(r)
    b.steady(call1="dialing")
    sequence(b, "dialing")
    told_modem(b, "ATD%s;" % A)


@scenario
def calls_service_gone(b):
    """In each part of a call."""
    s = line(b)
    b.dial(A)
    s.dialled()
    s.close()
    b.wait(lambda: dialled(b) == [A], "ATD")
    b.steady(call1="dialing")
    b.modem.end(b.modem.calls[0], 16)
    b.expect()
    for i, words in enumerate((["dialing"], ["dialing", "ringing"], ["dialing", "active"]), 2):
        s = line(b)
        b.dial(A)
        n = s.dialled()
        for w in words:
            s.word(n, w)
        s.close()
        b.expect()
        b.steady(2)
        b.is_true(b.events[-1].endswith("(error)"), "reason: %s" % b.events[-1])
        told_modem(b)
    s = line(b)
    s.ring()
    b.expect(call5="ringing-in")
    s.close()
    b.steady(3, call5="ringing-in")
    announce(b, A)
    b.steady(call5="ringing-in")
    told_modem(b, "AT+EAIC=0,1,1")
    b.is_true(len(b.states) == 5, "calls: %s" % b.states)


@scenario
def calls_last_words(b):
    """ModemManager closes the channel while the word that the INVITE goes out is on the way: not dialled again."""
    s = line(b)
    b.dial(A)
    n = s.dialled()
    s.raw("nonsense\n")
    s.word(n, "dialing")
    b.expect()
    b.steady(2)
    told_modem(b)


@scenario
def calls_bearer_lost(b):
    s = line(b)
    b.dial(A)
    n = s.dialled()
    s.word(n, "dialing")
    s.word(n, "active")
    b.expect(call1="active")
    b.slots[1].gone("ims")
    b.expect()
    s.ended(n, "network-lost")
    b.steady(2)
    told_modem(b)
    b.is_true(dialled(b) == [], "dialled")
    b.shows("no", "no-network")
    r = b.dial(A)       # no IMS now
    b.done(r)
    b.is_true(dialled(b) == [A], "dialled %s" % dialled(b))


@scenario
def calls_bearer_lost_before(b):
    s = line(b)
    r = b.dial(A)
    s.dialled()
    b.slots[1].gone("ims")
    b.done(r, 2)
    b.is_true(dialled(b) == [A], "dialled %s" % dialled(b))
    b.steady(call1="dialing")


@scenario
def calls_no_service(b):
    """Not on LTE any more: the modem's."""
    s = line(b)
    b.slots[1].register(2, 0)
    b.wait(lambda: s.all("net"), "net")
    b.done(b.dial(A))
    b.is_true(dialled(b) == [A] and not s.all("dial"), "dialled %s" % dialled(b))


@scenario
def calls_emergency(b):
    """Never over IMS, also with a call there and without a word of the service; the modem gets it at once."""
    s = line(b)
    b.modem.urc("+CEN1: 1,262")
    b.modem.urc('+CEN2: 1,"15500"', "+CEN2: 2,15600")
    pause(0.2)
    for i, n in enumerate(("112", "115500", "123", "15500", "15600", "+112", "1-1-2", "#31#112"), 1):
        b.modem.commands.clear()
        b.done(b.dial(n))
        b.is_true(len(dialled(b)) == 1, "%s: dialled %s" % (n, dialled(b)))
        b.modem.end(b.modem.calls[0], 16)
        b.expect()
    b.is_true(not s.all("dial"), "over IMS: %s" % s.all("dial"))
    b.dial(A)
    n = s.dialled()
    s.word(n, "dialing")
    s.word(n, "active")
    b.expect(call9="active")
    b.modem.commands.clear()
    start = time.monotonic()
    b.done(b.dial("112"))
    b.is_true(dialled(b) == ["112"] and time.monotonic() - start < 1, "dialled %s after %.1f s" % (dialled(b), time.monotonic() - start))
    s.told("hangup", n)
    b.steady(call10="dialing")      # and closes the channel, since the service says nothing
    b.is_true(not s.open, "the service was not told")


calls_emergency.setup = {"emergency": "115500" "21F3FF"}


@scenario
def calls_codes(b):
    """Service codes and very short numbers are the modem's."""
    s = line(b)
    for n in ("*31#030123401", "110", "118", "22"):
        b.modem.commands.clear()
        b.done(b.dial(n))
        b.is_true(len(dialled(b)) == 1, "%s: dialled %s" % (n, dialled(b)))
        b.modem.end(b.modem.calls[0], 16)
        b.expect()
    b.is_true(not s.all("dial"), "over IMS: %s" % s.all("dial"))


@scenario
def calls_not_ready(b):
    """Registered, but the service cannot make calls (no media path): all as without the extension."""
    s = line(b)
    s.ready(False)
    b.shows("yes", "none")
    b.done(b.dial(A))
    b.is_true(dialled(b) == [A] and not s.all("dial"), "dialled %s" % dialled(b))
    b.steady(call1="dialing")


class Before(Caller):
    level = {}


@scenario
def calls_service_without(b):
    """A service of before the extension."""
    s = line(b, kind=Before)
    b.shows("yes", "none")
    b.done(b.dial(A), 2)
    b.is_true(dialled(b) == [A], "dialled %s" % dialled(b))
    b.modem.end(b.modem.calls[0], 16)
    b.expect()
    announce(b, A)
    b.steady(1, call2="ringing-in")
    b.is_true({m["type"] for m in s.got} <= {"hello", "session", "net"}, "got %s" % s.got)
    s.word("n1", "incoming", leg="no")
    b.wait(lambda: not s.open, "end of the channel after a message it may not send")
    b.steady(1, call2="ringing-in")


@scenario
def calls_malformed(b):
    """Words with wrong values close the channel; those for other calls and generations change nothing."""
    s = line(b)
    s.word("n7", "ringing")
    s.ended("n8", "remote-hangup")
    s.send("call", s.now["generation"] - 1, call="n9", state="incoming", leg="no")
    b.steady(1)
    b.is_true(s.open and not b.states, "calls: %s" % b.states)
    for fields in ({"call": "N1", "state": "ringing"}, {"call": "n1", "state": "sleeping"}, {"call": "n1", "state": "ended"}, {"call": "n1", "state": "incoming"},
                   {"call": "n1", "state": "incoming", "leg": "no", "number": "sip:x"}, {"state": "ringing"}, {"call": "n" * 17, "state": "ringing"}):
        s.send("call", s.now["generation"], **fields)
        b.wait(lambda: not s.open, "end of the channel after %s" % fields)
        s = line(b)
    b.is_true(not b.states, "calls: %s" % b.states)


@scenario
def calls_one_at_a_time(b):
    """No second call beside one over IMS, whichever way and SIM."""
    s = line(b)
    n = s.ring()
    b.expect(call1="ringing-in")
    r = b.call("call1", "Accept")
    s.told("accept", n)
    s.word(n, "active")
    b.done(r)
    s.told("hangup", s.ring(B), reason="busy")
    b.is_true(not announce(b, B), "a call at the modem was let in")
    error(b, b.dial(B), "second call")
    b.steady(call1="active")
    error(b, b.voice("HoldAndAccept"), "IMS")
    b.done(b.voice("HangupAll"))
    s.told("hangup", n)
    s.ended(n, "local-hangup")
    b.expect()
    told_modem(b, "AT+EAIC=1,1,1")
    # a call at the modem
    c = announce(b, A)
    b.expect(call3="ringing-in")
    s.told("hangup", s.ring(B), reason="busy")
    b.modem.end(c, 16)
    b.expect()
    b.use(2)
    c = announce_other(b)
    s.told("hangup", s.ring(B), reason="busy")
    b.steady(1, call4="ringing-in")


def announce_other(b):
    m = b.modem
    m.primary = "1"
    c = m.add(True, "4930123403", 4)
    m.urc('+EAIC: %d,"%s",145,0,%d,,,0' % (c.idx, c.number, c.idx))
    pause(0.1)
    m.ring(c)
    m.urc(m.ecpi(c, 0))
    b.expect(call4="ringing-in")
    return c


@scenario
def calls_modem_undisturbed(b):
    """A call at the modem goes on whatever is said about IMS meanwhile, and a second one goes there, too."""
    s = line(b)
    s.ready(False)
    b.shows("yes", "none")
    c = announce(b, A)
    b.expect(call1="ringing-in")
    b.done(b.call("call1", "Accept"))
    b.expect(call1="active")
    b.modem.commands.clear()
    s.status("no", "no", "timeout")
    s.status("yes", "yes", until=1)
    s.ready()
    b.steady(call1="active")
    told_modem(b)
    b.done(b.dial(B))
    b.is_true(dialled(b) == [B] and not s.all("dial"), "dialled %s" % dialled(b))
    b.is_true(c in b.modem.calls, "ended")


@scenario
def calls_wish_off(b):
    """IMS is not wanted any more: the call goes on, and the registration ends after it."""
    s = line(b)
    n = s.ring()
    b.expect(call1="ringing-in")
    r = b.call("call1", "Accept")
    s.told("accept", n)
    s.word(n, "active")
    b.done(r)
    b.desire(False, wait=False)
    b.steady(call1="active")
    b.is_true(not s.all("stop"), "stop in the call")
    s.ended(n, "remote-hangup")
    b.expect()
    b.wait(lambda: s.all("stop"), "stop", 5)
    s.send("stopped", s.now["generation"])
    b.gone()


@scenario
def calls_flight_mode(b):
    s = line(b)
    b.dial(A)
    n = s.dialled()
    s.word(n, "dialing")
    s.word(n, "active")
    b.expect(call1="active")
    r = b.request(b.path, MM + ".Modem", "Enable", GLib.Variant("(b)", (False,)))
    b.wait(lambda: s.all("stop"), "stop")
    s.ended(n, "network-lost")
    s.send("stopped", s.now["generation"])
    b.wait(lambda: r, "Enable", 20)
    b.is_true(r[0] == "ok" and b.states == {"call1": "terminated"}, "Enable: %s, %s" % (r, b.states))
    b.is_true(not dialled(b), "dialled %s" % dialled(b))


@scenario
def calls_modem_gone(b):
    """The modem object goes in a call, because the card does."""
    s = line(b)
    b.dial(A)
    n = s.dialled()
    s.word(n, "dialing")
    s.word(n, "active")
    b.expect(call1="active")
    b.slots[1].urc("+ESIMS: 0,11")
    b.wait(lambda: s.all("stop"), "stop")
    b.expect()
    pause(3)
    b.is_true(not dialled(b), "dialled %s" % dialled(b))
    b.clean()


@scenario
def calls_modem_gone_while_it_rings(b):
    """... or ModemManager ends, with a call that waits for the other way."""
    s = line(b)
    n = s.ring()
    b.expect(call1="ringing-in")
    s.ended(n, "media-failed", "cs")
    pause(0.5)
    b.procs[1].terminate()
    b.wait_end(s)
    b.clean()


@scenario
def calls_client_forgets(b):
    """Tones are refused, and the call goes on; a deleted object ends it."""
    s = line(b)
    n = s.ring()
    b.expect(call1="ringing-in")
    r = b.call("call1", "Accept")
    s.told("accept", n)
    s.word(n, "active")
    b.done(r)
    path = next(p for p, x in b.paths.items() if x == "call1")
    error(b, b.request(path, MM + ".Call", "SendDtmf", GLib.Variant("(s)", ("1",))), "tones")
    b.steady(1, call1="active")
    b.done(b.request(b.path, MM + ".Modem.Voice", "DeleteCall", GLib.Variant("(o)", (path,))))
    s.told("hangup", n)
    s.ended(n, "local-hangup")
    pause(3.5)
    b.is_true(s.open, "channel closed")
    told_modem(b)


@scenario
def calls_hangup_without_answer(b):
    """The service does not end a call: it loses the channel, which does."""
    s = line(b)
    s.ring()
    b.expect(call1="ringing-in")
    r = b.call("call1", "Hangup")
    b.done(r, 5)
    b.expect()
    b.is_true(not s.open, "channel still open")
    b.is_true(not announce(b, A), "not refused")


@scenario
def calls_leg_out(b):
    """The modem has the call, too: ATD when the service asks for it, the states are the service's."""
    s = line(b)
    r = b.dial(A)
    n = s.dialled()
    b.is_true(not dialled(b), "dialled before the service asked for it")
    s.word(n, "leg")
    b.done(r)
    told_modem(b, "ATD%s;" % A)
    c = b.modem.calls[0]
    s.word(n, "dialing")
    b.steady(call1="dialing")
    b.modem.urc(b.modem.ecpi(c, 2))
    b.modem.connect(c)
    b.steady(call1="dialing")
    s.word(n, "ringing")
    b.steady(call1="ringing-out")
    s.word(n, "active")
    b.steady(call1="active")
    s.ended(n, "remote-hangup")
    b.expect()
    b.steady(1)     # the modem still has it
    b.modem.end(c, 16)
    b.steady()
    sequence(b, "dialing", "ringing-out", "active", "terminated")
    told_modem(b, "ATD%s;" % A)
    # hung up here, at the modem; and one the modem keeps
    r = b.dial(A)
    n = s.dialled(2)
    s.word(n, "leg")
    b.done(r)
    s.word(n, "dialing")
    s.word(n, "active")
    b.expect(call2="active")
    b.modem.commands.clear()
    h = b.call("call2", "Hangup")
    b.done(h)
    told_modem(b, "AT+CHLD=11")
    s.ended(n, "local-hangup")
    r = b.dial(A)
    n = s.dialled(3)
    s.word(n, "leg")
    b.done(r)
    s.word(n, "dialing")
    s.word(n, "active")
    b.expect(call3="active")
    b.modem.commands.clear()
    s.ended(n, "remote-hangup")
    b.steady(5)
    told_modem(b, "AT+CHLD=11")


@scenario
def calls_leg_in(b):
    """The word of the service and the report of the modem, whichever is first."""
    s = line(b)
    for i, first in enumerate((True, False), 1):
        b.modem.commands.clear()
        if first:
            n = s.ring(leg="yes")
            pause(0.3)
        announce(b, A)
        b.expect(**{"call%d" % i: "ringing-in"})
        if not first:
            n = s.ring(leg="yes")
        b.steady(1, **{"call%d" % i: "ringing-in"})
        b.done(b.call("call%d" % i, "Accept"))
        s.word(n, "active")
        b.steady(**{"call%d" % i: "active"})
        told_modem(b, "AT+EAIC=0,1,1", "ATA")
        s.ended(n, "remote-hangup")
        b.expect()
        b.modem.end(b.modem.calls[0], 16)
        b.steady()
    b.is_true(len(b.states) == 2 and not s.all("accept"), "calls: %s" % b.states)


@scenario
def calls_moved(b):
    """The network puts an active call to the circuit switched side: the same object, and it ends there."""
    s = line(b)
    n = s.ring()
    b.expect(call1="ringing-in")
    r = b.call("call1", "Accept")
    s.told("accept", n)
    s.word(n, "active")
    b.done(r)
    c = b.modem.add(True, A.lstrip("+"), 0)
    s.word(n, "moved")
    b.steady(call1="active")
    b.shows("yes", "none", voice="yes")
    b.done(b.call("call1", "Hangup"))
    b.expect()
    sequence(b, "added: ringing-in", "active", "terminated")
    told_modem(b, "AT+CHLD=1%d" % c.idx)


@scenario
def calls_generation_changes(b):
    """Another address on the bearer: the calls of the old one are over."""
    s = line(b)
    b.dial(A)
    n = s.dialled()
    s.word(n, "dialing")
    s.word(n, "active")
    b.expect(call1="active")
    old = s.now
    b.wires.router(int(old["dev"][5:]), base.socket.inet_pton(base.socket.AF_INET6, "2001:db8:aaaa::")[:8])
    pause(1)
    base.sh("ip", "addr", "del", old["address"] + "/64", "dev", old["dev"])
    s.session(5, 2)
    b.expect()
    b.shows("pending", "none")
    s.send("call", old["generation"], call=n, state="ended", reason="network-lost", retry="no")
    b.steady(1)
    s.status("yes", "yes")
    b.shows("yes", "none")
    s.ready()
    b.shows("yes", "none", voice="yes")
    told_modem(b)


# ==== with the real imsd ===============================================================

def real_line(b, media=True):
    b.provider()
    where = "%s/media" % b.dir
    b.media = base.bench.Media(where) if media else None
    b.desire(True)
    b.daemon(IMSD_MEDIA_DIR=where)
    _, reg2, flow, at = b.registered(voice="yes" if media else "no")
    b.use(1)
    b.modem.commands.clear()
    contact = base.re.search(r"<([^>]*)>", base.bench.header(reg2, "Contact")).group(1)
    return Wire(b, flow, at, contact)


class Wire:
    """The network's side of the calls."""

    def __init__(self, b, flow, at, contact):
        self.b, self.flow, self.at, self.contact, self.count = b, flow, at, contact, 0

    def until(self, start, seconds=5):
        m = self.b.thread(self.flow.until, start, seconds)
        self.b.is_true(m, "no " + start)
        return m

    def silent(self, start, seconds=1):
        self.b.is_true(not self.b.thread(self.flow.until, start, seconds), start)

    def answer(self, req, code, sdp=False):
        x = base.bench
        self.flow.send(x.answer(req, code, "x", ["Contact: <sip:net@[%s]:%d>" % (self.at, x.PORT_PS)] if code < 300 else [],
                                x.SDP % ("97 98", 97, 97, 98) if sdp else ""))

    def request(self, method, to="<tel:+99900000001>", sdp="", n=1, number=A):
        self.count += method == "INVITE"
        self.flow.send("%s %s SIP/2.0\r\nVia: SIP/2.0/TCP [%s]:%d;branch=z9hG4bKmt%d%s\r\nMax-Forwards: 70\r\nFrom: <tel:%s>;tag=far\r\nTo: %s\r\n"
                       "Call-ID: mt-%d\r\nCSeq: %d %s\r\nContact: <sip:far@[%s]:%d>\r\n%sContent-Length: %d\r\n\r\n%s" % (
                           method, self.contact, self.at, base.bench.PORT_PS, self.count, "" if method in ("INVITE", "CANCEL") else method, number, to,
                           self.count, n, method, self.at, base.bench.PORT_PS, "Content-Type: application/sdp\r\n" if sdp else "", len(sdp), sdp))

    def invite(self):
        self.request("INVITE", sdp=base.bench.SDP % ("107 111", 107, 107, 111))


@scenario
def real_calls_out(b):
    w = real_line(b)
    r = b.dial(A_HOME)
    inv = w.until("INVITE")
    b.done(r)
    w.answer(inv, 183, sdp=True)
    b.steady(call1="ringing-out")
    w.answer(inv, 200, sdp=True)
    w.until("ACK")
    b.steady(call1="active")
    b.is_true(b.media.all("media")[0]["codec"] == "AMR-WB", "media: %s" % b.media.got)
    h = b.call("call1", "Hangup")
    w.answer(w.until("BYE"), 200)
    b.done(h)
    b.expect()
    sequence(b, "dialing", "ringing-out", "active", "terminated")
    told_modem(b)


@scenario
def real_calls_out_other_way(b):
    """503 of the network: the modem's. 486: over. An emergency number of the network only (380): the modem's."""
    w = real_line(b)
    for i, (code, back) in enumerate(((503, True), (486, False), (380, True)), 1):
        b.modem.commands.clear()
        b.dial(A)
        w.answer(w.until("INVITE"), code)
        w.until("ACK")
        if back:
            b.wait(lambda: dialled(b) == [A], "ATD after %d" % code)
            b.steady(1, **{"call%d" % i: "dialing"})
            b.modem.end(b.modem.calls[0], 16)
        b.expect()
        b.is_true(len(dialled(b)) == back, "%d: dialled %s" % (code, dialled(b)))
    w.silent("INVITE")


@scenario
def real_calls_in(b):
    w = real_line(b)
    w.invite()
    w.until("SIP/2.0 180")
    b.steady(call1="ringing-in")
    r = b.call("call1", "Accept")
    ok = w.until("SIP/2.0 200")
    b.done(r)
    to = base.bench.header(ok, "To")
    w.request("ACK", to)
    b.steady(call1="active")
    w.request("BYE", to, n=2)
    w.until("SIP/2.0 200")
    b.expect()
    w.invite()
    w.until("SIP/2.0 180")
    b.expect(call2="ringing-in")
    w.request("CANCEL")
    w.until("SIP/2.0 200")
    w.until("SIP/2.0 487")
    b.expect()
    w.invite()
    w.until("SIP/2.0 180")
    b.expect(call3="ringing-in")
    r = b.call("call3", "Hangup")
    w.until("SIP/2.0 486")
    b.done(r)
    b.expect()
    told_modem(b)


@scenario
def real_calls_without_media(b):
    """As today: 480, and the call comes by the modem; dialled there."""
    w = real_line(b, media=False)
    w.invite()
    w.until("SIP/2.0 480")
    pause(1)
    b.is_true(not b.states, "calls: %s" % b.states)
    c = announce(b, A)
    b.steady(1, call1="ringing-in")
    b.modem.end(c, 16)
    b.expect()
    b.done(b.dial(A))
    b.is_true(dialled(b) == [A], "dialled %s" % dialled(b))
    w.silent("INVITE")


@scenario
def real_calls_media_lost(b):
    """The media path goes while it rings: 480, and the call that comes by the modem is the same one."""
    w = real_line(b)
    w.invite()
    w.until("SIP/2.0 180")
    b.expect(call1="ringing-in")
    b.media.close()
    w.until("SIP/2.0 480")
    b.steady(3, call1="ringing-in")
    announce(b, A_HOME)
    b.steady(call1="ringing-in")
    b.done(b.call("call1", "Accept"))
    b.steady(call1="active")
    sequence(b, "added: ringing-in", "active")
    b.shows("yes", "none")


@scenario
def real_calls_killed(b):
    """imsd dies in a call, and before the INVITE of another one."""
    w = real_line(b)
    b.dial(A)
    inv = w.until("INVITE")
    w.answer(inv, 200, sdp=True)
    b.expect(call1="active")
    b.daemons[1].kill()
    b.expect()
    told_modem(b)
    b.steady(1)


@scenario
def real_calls_modem_refuses(b):
    """The owner of the media path has no answer: circuit switched before ModemManager loses patience."""
    w = real_line(b)
    b.media.answers = ()
    r = b.dial(A)
    b.wait(lambda: dialled(b) == [A], "ATD", 7)
    b.done(r)
    b.steady(call1="dialing")
    b.shows("yes", "none", voice="yes")
    w.silent("INVITE")
