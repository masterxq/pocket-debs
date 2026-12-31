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
    b.is_true(b.modem.commands.count("AT+CEN?") == 1, "asked for the emergency numbers: %s" % b.modem.commands)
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
    b.modem.emergency = [(1, "15500"), (2, "15600"), (4, "15700")]
    for i, n in enumerate(("112", "115500", "123", "15500", "15700", "15600", "+112", "1-1-2", "#31#112"), 1):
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
    b.expect(call10="active")
    b.modem.commands.clear()
    start = time.monotonic()
    b.done(b.dial("112"))
    b.is_true(dialled(b) == ["112"] and time.monotonic() - start < 1, "dialled %s after %.1f s" % (dialled(b), time.monotonic() - start))
    s.told("hangup", n)
    b.steady(call11="dialing")      # and closes the channel, since the service says nothing
    b.is_true(not s.open, "the service was not told")


@scenario
def calls_emergency_numbers_unknown(b):
    """The network's numbers count when they are needed: a list that changed, one written with single line ends, and
    without an answer the call is the modem's."""
    s = line(b)
    b.modem.urc("+CEN1:1,262,02")
    b.modem.urc("+CEN2:1,15500")
    b.modem.emergency = [(1, "15600")]
    for i, number in enumerate((A, "15500"), 1):
        b.dial(number)
        n = s.dialled(i)
        r = b.call("call%d" % i, "Hangup")
        s.told("hangup", n)
        s.ended(n, "local-hangup")
        b.done(r)
    b.done(b.dial("15600"))
    b.is_true(dialled(b) == ["15600"], "dialled %s" % dialled(b))
    b.modem.end(b.modem.calls[0], 16)
    b.expect()
    b.modem.commands.clear()
    b.modem.fail["+CEN?"] = "+CEN1:1,262,02\r\n+CEN2:1,15700\r\n+CEN2:1,15800\r\n\r\nOK"
    b.done(b.dial("15700"))
    b.modem.end(b.modem.calls[0], 16)
    b.expect()
    b.done(b.dial("15800"))
    b.modem.end(b.modem.calls[0], 16)
    b.expect()
    b.is_true(dialled(b) == ["15700", "15800"], "dialled %s" % dialled(b))
    b.modem.commands.clear()
    b.modem.fail["+CEN?"] = "ERROR"
    b.done(b.dial(A))
    b.modem.end(b.modem.calls[0], 16)
    b.expect()
    del b.modem.fail["+CEN?"]
    b.modem.hold.add("+CEN?")
    start = time.monotonic()
    b.done(b.dial(A), 5)
    b.is_true(2.5 < time.monotonic() - start < 4.5, "after %.1f s" % (time.monotonic() - start))
    b.is_true(dialled(b) == [A, A] and len(s.all("dial")) == 2, "dialled %s" % dialled(b))


@scenario
def calls_ends_before_it_is_dialled(b):
    """Hung up, or the service gone, while the modem is asked."""
    s = line(b)
    b.modem.hold.add("+CEN?")
    r = b.dial(A)
    b.wait(lambda: "AT+CEN?" in b.modem.commands, "the question")
    b.done(b.call("call1", "Hangup"))
    b.modem.release()
    b.steady(1)
    b.is_true(not s.all("dial") and not dialled(b) and s.open, "dialled")
    b.modem.hold.add("+CEN?")
    r = b.dial(A)
    pause(0.2)
    s.close()
    pause(0.2)
    b.modem.release()
    b.done(r)
    b.steady(call2="dialing")
    b.is_true(dialled(b) == [A], "dialled %s" % dialled(b))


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
def calls_one_way_at_a_time(b):
    """No call at the modem beside one over IMS and the other way round, on both SIM cards."""
    s = line(b)
    n = s.ring()
    b.expect(call1="ringing-in")
    r = b.call("call1", "Accept")
    s.told("accept", n)
    s.word(n, "active")
    b.done(r)
    b.is_true(not announce(b, B), "a call at the modem was let in")
    for number in ("22", "*31#030123401"):      # not for IMS, and the modem would dial them beside the call
        error(b, b.dial(number), "second call")
    s.ready(False)
    error(b, b.dial(B), "second call")
    b.steady(call1="active")
    s.ready()
    b.done(b.voice("HangupAll"))
    s.told("hangup", n)
    s.ended(n, "local-hangup")
    b.expect()
    told_modem(b, "AT+EAIC=1,1,1")
    # a call at the modem
    c = announce(b, A)
    b.expect(call5="ringing-in")
    s.told("hangup", s.ring(B), reason="busy")
    b.modem.end(c, 16)
    b.expect()
    b.use(2)
    c = announce_other(b)
    s.told("hangup", s.ring(B), reason="busy")
    b.steady(1, call6="ringing-in")


def announce_other(b):
    m = b.modem
    m.primary = "1"
    c = m.add(True, "4930123403", 4)
    m.urc('+EAIC: %d,"%s",145,0,%d,,,0' % (c.idx, c.number, c.idx))
    pause(0.1)
    m.ring(c)
    m.urc(m.ecpi(c, 0))
    b.expect(call6="ringing-in")
    return c


# ---- the other SIM card

@scenario
def calls_other_sim(b):
    """In a call over IMS: nothing comes in or goes out at the modem by the other SIM card, but an emergency call."""
    s, n = talking(b)
    b.use(2)
    b.modem.primary = "1"
    b.modem.commands.clear()
    b.is_true(not announce(b, B), "a call on the other SIM card was let in")
    error(b, b.dial(B), "other SIM")
    b.steady(call1="active")
    told_modem(b, "AT+EAIC=1,1,1")
    b.modem.commands.clear()
    r = b.dial("112")
    b.done(r)
    b.is_true(dialled(b) == ["112"], "dialled %s" % dialled(b))
    s.told("hangup", n)
    s.ended(n, "local-hangup")
    b.steady(1, call3="dialing")


@scenario
def calls_other_sim_after(b):
    """... and before and after it everything does, also while a caller is expected to come another way."""
    s = line(b)
    n = s.ring()
    b.expect(call1="ringing-in")
    s.ended(n, "media-failed", "cs")
    b.use(2)
    b.modem.primary = "1"
    c = announce(b, B)
    b.is_true(c, "refused")
    b.expect(call1="ringing-in", call2="ringing-in")
    b.modem.end(c, 16)
    b.expect(call1="ringing-in")
    b.expect(14)
    b.done(b.dial(B))
    b.is_true(dialled(b) == [B], "dialled %s" % dialled(b))
    # a call goes out there: here ATD, as without IMS
    b.use(1)
    b.modem.commands.clear()
    b.done(b.dial(A))
    b.is_true(dialled(b) == [A] and not s.all("dial"), "dialled %s" % dialled(b))


# ---- two calls: what tests/calls has for the modem

def talking(b):
    s = line(b)
    n = s.ring()
    b.expect(call1="ringing-in")
    r = b.call("call1", "Accept")
    s.told("accept", n)
    s.word(n, "active")
    b.done(r)
    b.expect(call1="active")
    return s, n


def waiting(b, second=B):
    s, n1 = talking(b)
    n2 = s.ring(second)
    b.expect(call1="active", call2="waiting")
    return s, n1, n2


def switched(b, s, count, **fields):
    """The last command for two calls."""
    b.wait(lambda: len(s.all("switch")) >= count, "switch %d" % count, 3)
    m = s.all("switch")[-1]
    got = {k: m.get(k) for k in ("from", "to", "end")}
    want = dict({"from": None, "to": None, "end": "no"}, **{k.rstrip("_"): v for k, v in fields.items()})
    b.is_true(len(s.all("switch")) == count and got == want, "switch %s, expected %s" % (got, want))
    return m["id"]


def finish(s, i, ok=True):
    s.send("done", s.now["generation"], id=i, ok="yes" if ok else "no")


def swap(b, s, count, one, other, **now):
    """HoldAndAccept: the sound goes from one to the other."""
    r = b.voice("HoldAndAccept")
    i = switched(b, s, count, from_=one, **({"to": other} if other else {}))
    s.word(one, "held")
    if other:
        s.word(other, "active")
    pause(0.1)
    b.is_true(not r, "did not wait for the service")
    finish(s, i)
    b.done(r)
    b.steady(**now)


@scenario
def calls_two_hold_and_swap(b):
    s, n1, n2 = waiting(b)
    swap(b, s, 1, n1, n2, call1="held", call2="active")
    b.steady(6.5, call1="held", call2="active")
    swap(b, s, 2, n2, n1, call1="active", call2="held")
    swap(b, s, 3, n1, n2, call1="held", call2="active")
    r = b.call("call2", "Hangup")
    s.told("hangup", n2)
    s.ended(n2, "local-hangup")
    b.done(r)
    b.steady(call1="held")
    r = b.voice("HoldAndAccept")
    i = switched(b, s, 4, to=n1)
    s.word(n1, "active")
    finish(s, i)
    b.done(r)
    b.steady(call1="active")
    told_modem(b)
    b.is_true(sum(" added" in e for e in b.events) == 2, "events %s" % b.events)


@scenario
def calls_hold_alone(b):
    s, n = talking(b)
    swap(b, s, 1, n, None, call1="held")
    r = b.call("call1", "Hangup")
    s.told("hangup", n)
    s.ended(n, "local-hangup")
    b.done(r)
    b.steady()


@scenario
def calls_two_hangup_and_accept(b):
    s, n1, n2 = waiting(b)
    r = b.voice("HangupAndAccept")
    i = switched(b, s, 1, from_=n1, to=n2, end="yes")
    s.ended(n1, "local-hangup")
    pause(0.3)
    b.expect(call2="waiting")
    s.word(n2, "active")
    finish(s, i)
    b.done(r)
    b.steady(call2="active")
    b.is_true(not any("call2" in e and "ringing-in" in e for e in b.events), "it rang in between: %s" % b.events)
    told_modem(b)


@scenario
def calls_two_hangup_all(b):
    s, n1, n2 = waiting(b)
    b.done(b.voice("HangupAll"))
    for n in (n1, n2):
        s.told("hangup", n)
        s.ended(n, "local-hangup")
    b.steady()
    b.is_true(s.open, "channel closed")
    told_modem(b)


@scenario
def calls_two_reject(b):
    s, n1, n2 = waiting(b)
    r = b.call("call2", "Hangup")
    s.told("hangup", n2)
    s.ended(n2, "local-hangup")
    b.done(r)
    b.steady(call1="active")


@scenario
def calls_two_accept_twice(b):
    s, n1, n2 = waiting(b)
    r = b.voice("HoldAndAccept")
    i = switched(b, s, 1, from_=n1, to=n2)
    for again in (b.voice("HoldAndAccept"), b.voice("HangupAndAccept")):
        error(b, again, "under way")
    s.word(n1, "held")
    s.word(n2, "active")
    finish(s, i)
    b.done(r)
    b.steady(call1="held", call2="active")
    switched(b, s, 1, from_=n1, to=n2)


@scenario
def calls_two_accept_after_first_ended(b):
    """The first call is over there, the word about it still under way; and then none is left to hold."""
    s, n1, n2 = waiting(b)
    r = b.voice("HoldAndAccept")
    i = switched(b, s, 1, from_=n1, to=n2)
    s.ended(n1, "remote-hangup")
    s.word(n2, "active")
    finish(s, i)
    b.done(r)
    b.steady(call2="active")


@scenario
def calls_two_and_a_third(b):
    s, n1, n2 = waiting(b)
    swap(b, s, 1, n1, n2, call1="held", call2="active")
    n3 = s.ring(A)
    b.expect(call1="held", call2="active", call3="waiting")
    error(b, b.voice("HoldAndAccept"), "held call already")
    error(b, b.call("call3", "Accept"), "not ringing")      # as for the modem's: with the commands for two calls only
    error(b, b.dial(A), "second call")
    b.steady(call1="held", call2="active", call3="waiting")
    r = b.voice("HangupAndAccept")
    i = switched(b, s, 2, from_=n2, to=n3, end="yes")
    s.ended(n2, "local-hangup")
    s.word(n3, "active")
    finish(s, i)
    b.done(r)
    b.steady(call1="held", call3="active")
    error(b, b.dial(A), "two calls")
    b.steady(call1="held", call3="active")


@scenario
def calls_two_first_ends(b):
    s, n1, n2 = waiting(b)
    s.ended(n1, "remote-hangup")
    b.steady(call2="ringing-in")
    r = b.call("call2", "Accept")
    s.told("accept", n2)
    s.word(n2, "active")
    b.done(r)
    b.steady(call2="active")
    b.is_true(not s.all("switch"), "switch")


@scenario
def calls_two_active_ends_while_held(b):
    """One held, one waiting: the waiting one still waits, and is accepted without touching the held one."""
    s, n1, n2 = waiting(b)
    swap(b, s, 1, n1, n2, call1="held", call2="active")
    n3 = s.ring(A)
    b.expect(call1="held", call2="active", call3="waiting")
    s.ended(n2, "remote-hangup")
    b.steady(call1="held", call3="waiting")
    r = b.voice("HoldAndAccept")
    s.told("accept", n3)
    s.word(n3, "active")
    b.done(r)
    b.steady(call1="held", call3="active")
    s.ended(n1, "remote-hangup")
    b.steady(call3="active")


@scenario
def calls_two_caller_gone_before_accept(b):
    """The second caller hangs up meanwhile: the first call is active, as the service left it."""
    s, n1, n2 = waiting(b)
    r = b.voice("HoldAndAccept")
    i = switched(b, s, 1, from_=n1, to=n2)
    s.word(n1, "held")
    s.ended(n2, "remote-hangup")
    s.word(n1, "active")
    finish(s, i, False)
    error(b, r, "ended")
    b.steady(call1="active")


@scenario
def calls_two_hold_refused(b):
    s, n1, n2 = waiting(b)
    r = b.voice("HoldAndAccept")
    finish(s, switched(b, s, 1, from_=n1, to=n2), False)
    error(b, r, "could not be held")
    b.steady(call1="active", call2="waiting")
    r = b.dial(A)
    error(b, r, "second call")
    b.steady(call1="active", call2="waiting")


@scenario
def calls_two_retry(b):
    """No other way beside a call: the network would ring at a modem that does not know of the first one."""
    s, n1, n2 = waiting(b)
    s.ended(n2, "media-failed", "cs")
    b.steady(call1="active")
    b.is_true(not announce(b, B), "let in")


@scenario
def calls_two_service_gone(b):
    """... or silent."""
    s, n1, n2 = waiting(b)
    r = b.voice("HoldAndAccept")
    switched(b, s, 1, from_=n1, to=n2)
    s.close()
    error(b, r, "gone|ended")
    b.expect(call2="ringing-in")        # it comes the other way now, if the caller waits
    b.is_true(announce(b, B), "refused")
    b.steady(call2="ringing-in")


@scenario
def calls_two_silent_service(b):
    s, n1 = talking(b)
    r = b.voice("HoldAndAccept")
    switched(b, s, 1, from_=n1)
    start = time.monotonic()
    b.wait(lambda: r, "answer", 24)
    b.is_true(r[0] != "ok" and time.monotonic() - start > 18 and not s.open, "answer %s" % r)
    b.expect()


@scenario
def calls_second_out(b):
    """The active call is held first, then the second one is dialled."""
    s, n1 = talking(b)
    r = b.dial(B)
    i = switched(b, s, 1, from_=n1)
    pause(0.3)
    b.is_true(not s.all("dial"), "dialled before the first one was held")
    error(b, b.dial(A), "second call")
    s.word(n1, "held")
    finish(s, i)
    n = s.dialled()
    s.word(n, "dialing")
    b.done(r)
    b.expect(call1="held", call2="dialing")
    s.told("hangup", s.ring(A), reason="busy")      # not while the outgoing one is open
    error(b, b.voice("HoldAndAccept"), "set up")
    s.word(n, "ringing")
    s.word(n, "active")
    b.steady(call1="held", call2="active")
    swap(b, s, 2, n, n1, call1="active", call2="held")
    b.is_true(not dialled(b), "ATD")


@scenario
def calls_second_out_fails(b):
    """Never by the modem while there is a call over IMS, whatever the reason."""
    s, n1 = talking(b)
    # the hold
    r = b.dial(B)
    finish(s, switched(b, s, 1, from_=n1), False)
    error(b, r, "ended")
    b.steady(call1="active")
    # the call itself, before and after the first word
    r = b.dial(B)
    i = switched(b, s, 2, from_=n1)
    s.word(n1, "held")
    finish(s, i)
    s.ended(s.dialled(), "error", "cs")
    error(b, r, "ended")
    b.steady(call1="held")
    r = b.dial(B)       # nothing to hold any more
    n = s.dialled(2)
    s.word(n, "dialing")
    b.done(r)
    s.ended(n, "unreachable", "cs")
    b.steady(call1="held")
    # the modem has no answer to the question for the emergency numbers
    b.modem.fail["+CEN?"] = "ERROR"
    error(b, b.dial(B), "ended")
    b.steady(call1="held")
    b.is_true(not dialled(b) and len(s.all("switch")) == 2 and len(s.all("dial")) == 2, "dialled %s, %s" % (dialled(b), s.got))


@scenario
def calls_second_out_first_ends(b):
    """The first caller hangs up while being held: the second call goes on; and hung up here before it was dialled."""
    s, n1 = talking(b)
    r = b.dial(B)
    i = switched(b, s, 1, from_=n1)
    s.ended(n1, "remote-hangup")
    finish(s, i, False)
    n = s.dialled()
    s.word(n, "dialing")
    b.done(r)
    s.word(n, "active")
    b.steady(call2="active")
    b.dial(A)
    i = switched(b, s, 2, from_=n)
    b.done(b.call("call3", "Hangup"))
    s.word(n, "held")
    finish(s, i)
    b.steady(call2="held")
    b.is_true(len(s.all("dial")) == 1 and s.open, "dialled")


@scenario
def calls_second_out_emergency(b):
    """Every call over IMS ends for it, also when only the network knows the number."""
    s, n1 = talking(b)
    b.modem.emergency = [(1, "15600")]
    r = b.dial("15600")
    i = switched(b, s, 1, from_=n1)
    s.word(n1, "held")
    finish(s, i)
    b.done(r)
    b.is_true(dialled(b) == ["15600"] and not s.all("dial"), "dialled %s" % dialled(b))
    s.told("hangup", n1)
    s.ended(n1, "local-hangup")
    b.steady(1, call2="dialing")


@scenario
def calls_tones(b):
    s, n = talking(b)
    path = next(p for p, x in b.paths.items() if x == "call1")

    def tones(digits):
        return b.request(path, MM + ".Call", "SendDtmf", GLib.Variant("(s)", (digits,)))

    r = tones("1")
    s.told("dtmf", n, digits="1")
    pause(0.3)
    b.is_true(not r, "did not wait for the service")
    finish(s, s.all("dtmf")[-1]["id"])
    b.done(r)
    one, two = tones("*#0a"), tones("9")
    s.told("dtmf", n, digits="*#0A")
    s.told("dtmf", n, digits="9")
    finish(s, s.all("dtmf")[-1]["id"], False)
    error(b, two, "not sent")
    finish(s, s.all("dtmf")[-2]["id"])
    b.done(one)
    for wrong in ("", "1x", "1\nid=7", "1" * 33):
        error(b, tones(wrong), "(?i)tones|argument")
    b.is_true(len(s.all("dtmf")) == 3 and s.open, "sent: %s" % s.all("dtmf"))
    r = tones("5")
    s.told("dtmf", n, digits="5")
    s.ended(n, "remote-hangup")
    s.close()
    error(b, r, "not sent")
    b.expect()
    told_modem(b)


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
    """A deleted object ends the call."""
    s = line(b)
    n = s.ring()
    b.expect(call1="ringing-in")
    r = b.call("call1", "Accept")
    s.told("accept", n)
    s.word(n, "active")
    b.done(r)
    path = next(p for p, x in b.paths.items() if x == "call1")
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


@scenario
def real_calls_silent_network(b):
    """No answer to the INVITE: circuit switched after 5 s, one object, and a late answer makes no second call."""
    w = real_line(b)
    r = b.dial(A)
    inv, start = w.until("INVITE"), time.monotonic()
    b.done(r)
    b.wait(lambda: dialled(b), "ATD", 8)
    b.is_true(4 < time.monotonic() - start < 6.5, "after %.1f s" % (time.monotonic() - start))
    b.steady(1, call1="dialing")
    b.modem.connect(b.modem.calls[0])
    b.expect(call1="active")
    w.answer(inv, 200, sdp=True)
    w.until("ACK")
    w.answer(w.until("BYE"), 200)
    b.steady(call1="active")
    sequence(b, "dialing", "active")
    told_modem(b, "ATD%s;" % A)


def answered(b, w):
    """call1, dialled."""
    b.dial(A)
    w.answer(w.until("INVITE"), 200, sdp=True)
    w.until("ACK")
    b.expect(call1="active")


def change(w, direction, code=200):
    """The network's answer when one side is held or resumed."""
    inv = w.until("INVITE")
    w.b.is_true("a=%s\r" % direction in inv and "tag=" in base.bench.header(inv, "To"), "not %s in the call: %s" % (direction, inv))
    w.answer(inv, code, sdp=code < 300)
    w.until("ACK")


@scenario
def real_calls_two(b):
    """Hold and accept, swap, tones, end one, resume the other; never two with the sound."""
    w = real_line(b)
    answered(b, w)
    w.invite()
    b.is_true("call-waiting" in w.until("SIP/2.0 180"), "the caller is not told that the call waits")
    b.expect(call1="active", call2="waiting")
    r = b.voice("HoldAndAccept")
    change(w, "sendonly")
    to = base.bench.header(w.until("SIP/2.0 200"), "To")
    w.request("ACK", to)
    b.done(r)
    b.steady(call1="held", call2="active")
    r = b.voice("HoldAndAccept")
    change(w, "sendonly")
    change(w, "sendrecv")
    b.done(r)
    b.steady(call1="active", call2="held")
    path = next(p for p, x in b.paths.items() if x == "call1")
    b.done(b.request(path, MM + ".Call", "SendDtmf", GLib.Variant("(s)", ("12#",))))
    b.is_true(b.media.all("dtmf")[-1]["digits"] == "12#", "tones: %s" % b.media.got)
    r = b.call("call1", "Hangup")
    w.answer(w.until("BYE"), 200)
    b.done(r)
    b.steady(call2="held")
    r = b.voice("HoldAndAccept")
    change(w, "sendrecv")
    b.done(r)
    b.steady(call2="active")
    w.request("BYE", to, n=2)
    w.until("SIP/2.0 200")
    b.expect()
    told_modem(b)


@scenario
def real_calls_two_hangup_and_accept(b):
    w = real_line(b)
    answered(b, w)
    w.invite()
    w.until("SIP/2.0 180")
    b.expect(call1="active", call2="waiting")
    r = b.voice("HangupAndAccept")
    w.answer(w.until("BYE"), 200)
    w.request("ACK", base.bench.header(w.until("SIP/2.0 200"), "To"))
    b.done(r)
    b.steady(call2="active")


@scenario
def real_calls_two_hold_refused(b):
    w = real_line(b)
    answered(b, w)
    w.invite()
    w.until("SIP/2.0 180")
    b.expect(call1="active", call2="waiting")
    r = b.voice("HoldAndAccept")
    change(w, "sendonly", 488)
    error(b, r, "held")
    b.steady(call1="active", call2="waiting")
    w.request("CANCEL")
    w.until("SIP/2.0 487")
    b.steady(call1="active")


@scenario
def real_calls_second_out(b):
    w = real_line(b)
    answered(b, w)
    r = b.dial(B)
    change(w, "sendonly")
    inv = w.until("INVITE")
    b.is_true("tag=" not in base.bench.header(inv, "To") and B[1:] in inv.split("\r")[0], "INVITE: %s" % inv)
    b.done(r)
    w.answer(inv, 180)
    b.steady(call1="held", call2="ringing-out")
    w.answer(inv, 200, sdp=True)
    w.until("ACK")
    b.steady(call1="held", call2="active")
    r = b.dial(A)
    error(b, r, "two calls")
    b.done(b.voice("HangupAll"))
    for _ in range(2):
        w.answer(w.until("BYE"), 200)
    b.expect()
    # refused by the network: not at the modem while the first one is there (at once: an idle connection is closed)
    b.dial(A)
    w.answer(w.until("INVITE"), 200, sdp=True)
    w.until("ACK")
    b.expect(call4="active")
    b.dial(B)
    change(w, "sendonly")
    w.answer(w.until("INVITE"), 503)
    w.until("ACK")
    b.steady(call4="held")
    told_modem(b)
