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
        if state == "moved":
            for slot in self.b.slots.values():
                slot.legs.clear()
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
    b.expect(5)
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
    b.slots[1].reject["ims"] = 5868
    b.slots[1].gone("ims")
    b.expect()
    s.ended(n, "network-lost")
    b.steady(2)
    told_modem(b)
    b.is_true(dialled(b) == [], "dialled")
    b.shows("no", "data-rejected")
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
    pause(0.3)                  # the modem has a way of its own: its call must not come before this message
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


# ---- calls the modem has a part in ("leg"): it has their context and their sound, and asks the service

def offer(b, number=A, mode=20, idx=1):
    """The service has a call from the network and gives it to the modem, which asks here first."""
    m = b.modem
    c, before = calls.Call(idx, True, number.lstrip("+"), 4), len(m.commands)
    m.urc('+EAIC: %d,"%s",%d,%d,7,,,0' % (c.idx, c.number, 145 if c.number else 128, mode))
    b.wait(lambda: any(x.startswith("AT+EAIC=") for x in m.commands[before:]), "an answer for the call", 2)
    return c if "AT+EAIC=0,%d,7" % idx in m.commands[before:] else None


def rings(b, c):
    b.modem.calls.append(c)
    b.modem.ring(c)
    b.modem.urc(b.modem.ecpi(c, 0), b.modem.ecpi(c, 4))


def leg_rings(b, s, number=A, n="call1"):
    c = offer(b, number)
    b.is_true(c, "the call was refused")
    b.modem.legs.add(c.idx)
    w = s.ring(number, leg="yes")
    rings(b, c)
    b.expect(**{n: "ringing-in"})
    return c, w


def leg_waits(b, s, number=B, n="call2", idx=2, state="waiting"):
    """A call beside another one."""
    c = offer(b, number, idx=idx)
    b.is_true(c, "the call was refused")
    b.modem.legs.add(c.idx)
    w = s.ring(number, leg="yes")
    b.modem.calls.append(c)
    b.modem.urc(b.modem.ccwa(c), b.modem.ecpi(c, 0))
    b.wait(lambda: b.states.get(n) == state, "%s of %s" % (state, n), 2)
    return c, w


def leg_dials(b, s, *words, count=1, number=A):
    r = b.dial(number)
    w = s.dialled(count)
    s.word(w, "leg")
    b.done(r)
    b.modem.legs.add(b.modem.calls[0].idx)
    for x in words:
        s.word(w, x)
    return w, b.modem.calls[0]


def leg_talks(b):
    """Dialled and answered."""
    s = line(b)
    w, c = leg_dials(b, s, "dialing", "ringing", "active")
    b.expect(call1="active")
    b.modem.commands.clear()
    return s, w, c


def nothing_to_service(b, s):
    """The modem asks the service, so there is nothing for it from here."""
    b.is_true(not any(s.all(k) for k in ("accept", "hangup", "dtmf")), "said to the service: %s" % s.got)


@scenario
def leg_out_number(b):
    """The modem gets the number the service has, whatever the client put between the digits."""
    s = line(b)
    leg_dials(b, s, number="030 (123) 401-0")
    b.is_true(s.all("dial")[0]["number"] == "0301234010" and dialled(b) == ["0301234010"], "%s, %s" % (s.all("dial"), dialled(b)))


@scenario
def leg_out_refused(b):
    """The modem refuses ATD, the network the call: dialled once each."""
    s = line(b)
    b.modem.fail["D%s;" % A] = "+CME ERROR: 30"
    r = b.dial(A)
    n = s.dialled()
    s.word(n, "leg")
    error(b, r, "(?i)network|service|30")
    b.expect()
    s.word(n, "moved")
    b.steady(1)
    b.modem.fail.clear()
    for i, (reason, want) in enumerate((("refused", "refused-or-busy"), ("unreachable", "error")), 2):
        n, c = leg_dials(b, s, "dialing", count=i)
        s.ended(n, reason, "cs")
        b.expect()
        b.is_true(b.events[-1].endswith("(%s)" % want), "reason: %s" % b.events[-1])
        b.modem.end(c, 17)
        b.steady(1)
    told_modem(b, *["ATD%s;" % A] * 3)
    nothing_to_service(b, s)


@scenario
def leg_out_moved(b):
    """The network has no such call over IMS, and the modem goes on by itself: one ATD, the same object, its own states."""
    s = line(b)
    n, c = leg_dials(b, s, "dialing")
    b.modem.urc(b.modem.ecpi(c, 5).replace("5,0,", "5,1,", 1))      # already before the word
    b.steady(1, call1="dialing")
    s.word(n, "moved")
    b.expect(2, call1="ringing-out")
    b.modem.connect(c)
    b.steady(call1="active")
    s.close()
    b.done(b.voice("HoldAndAccept"))
    b.expect(call1="held")
    b.done(b.call("call1", "Hangup"))
    b.steady(3)
    told_modem(b, "ATD%s;" % A, "AT+CHLD=2", "AT+CHLD=11")
    b.is_true(len(b.states) == 1, "calls: %s" % b.states)


@scenario
def leg_out_moved_at_once(b):
    """... or it never asked the service, and has not told the id of the call."""
    s = line(b)
    b.modem.progress = False
    n, c = leg_dials(b, s)
    s.word(n, "moved")
    b.steady(1, call1="dialing")
    b.modem.progress = True
    b.modem.connect(c)
    b.steady(call1="active")
    b.done(b.call("call1", "Hangup"))
    told_modem(b, "ATD%s;" % A, "AT+CHLD=11")


@scenario
def leg_out_silent(b):
    """No word after ATD: the states of the modem count, and the channel stays."""
    s = line(b)
    n, c = leg_dials(b, s)
    b.modem.connect(c)
    b.modem.legs.clear()        # the service has no part in it
    b.steady(7, call1="dialing")
    b.expect(5, call1="active")
    b.is_true(s.open and dialled(b) == [A], "open %s, dialled %s" % (s.open, dialled(b)))
    s.word(n, "dialing")
    b.steady(1, call1="active")
    b.modem.end(c, 16)
    b.expect()


@scenario
def leg_in_order(b):
    """The ring of the modem and the word of the service, whichever is first; the caller in another spelling, or none."""
    s = line(b)
    for i, (first, told, word) in enumerate(((True, A, A), (False, A, A), (True, A, A_HOME), (False, A, A_HOME), (True, "", ""), (False, "", "")), 1):
        name = "call%d" % i
        b.modem.commands.clear()
        c = offer(b, told)
        if first:
            n = s.ring(word, leg="yes")
            pause(0.2)
        rings(b, c)
        b.expect(**{name: "ringing-in"})
        if not first:
            n = s.ring(word, leg="yes")
        b.steady(1, **{name: "ringing-in"})
        r = b.call(name, "Accept")
        b.wait(lambda: "ATA" in b.modem.commands, "ATA")
        s.word(n, "active")
        b.done(r)
        b.steady(2.5, **{name: "active"})
        told_modem(b, "AT+EAIC=0,1,7", "ATA")
        s.ended(n, "remote-hangup")
        b.expect()
        b.modem.end(c, 16)
        b.steady(1)
        b.is_true(len(b.states) == i, "calls: %s" % b.states)
    nothing_to_service(b, s)


@scenario
def leg_in_answer(b):
    """The modem answers ATA when the service is through: longer than an ordinary call takes, and only once."""
    s = line(b)
    c, n = leg_rings(b, s)
    b.modem.hold = {"A"}
    r = b.call("call1", "Accept")
    r2 = b.call("call1", "Accept")
    b.wait(lambda: "ATA" in b.modem.commands, "ATA")
    b.steady(4, call1="ringing-in")
    b.is_true(not r and not r2, "Accept: %s %s" % (r, r2))
    s.word(n, "active")
    b.done(r)
    b.done(r2)
    b.steady(1, call1="active")
    b.modem.release()
    b.steady(call1="active")
    told_modem(b, "AT+EAIC=0,1,7", "ATA")
    b.done(b.call("call1", "Hangup"))
    b.steady(1)
    told_modem(b, "AT+EAIC=0,1,7", "ATA", "AT+CHLD=11")
    nothing_to_service(b, s)


@scenario
def leg_in_answer_silent(b):
    """The service does not answer the modem: the channel is closed, and the modem says how it ends."""
    s = line(b)
    c, n = leg_rings(b, s)
    b.modem.hold = {"A"}
    r = b.call("call1", "Accept")
    b.wait(lambda: not s.open, "end of the channel", 12)
    c.stat = 4
    b.steady(1, call1="ringing-in")
    b.modem.calls.remove(c)
    b.modem.urc(b.modem.ecpi(c, 133, 16))
    b.expect()
    b.modem.held, b.modem.hold = [], set()
    b.modem.send(b.modem.primary, "\r\nNO CARRIER\r\n\r\nERROR\r\n")
    b.wait(lambda: r, "answer")
    b.steady(1)
    b.is_true(len(b.states) == 1, "calls: %s" % b.states)


@scenario
def leg_in_answer_refused(b):
    """The caller was gone."""
    s = line(b)
    c, n = leg_rings(b, s)
    b.modem.fail["A"] = "+CME ERROR: 100"
    error(b, b.call("call1", "Accept"), ".")
    b.expect()
    s.ended(n, "remote-hangup")
    calls.Modem.gone(b.modem, c)
    b.steady(4)
    told_modem(b, "AT+EAIC=0,1,7", "ATA")


@scenario
def leg_in_rejected(b):
    """Rejected at the modem; the caller is not offered again circuit switched, but when he calls anew over IMS."""
    s = line(b)
    c, n = leg_rings(b, s)
    b.done(b.call("call1", "Hangup"))
    s.ended(n, "local-hangup")
    b.steady(1)
    told_modem(b, "AT+EAIC=0,1,7", "AT+CHLD=11")
    nothing_to_service(b, s)
    b.is_true(not offer(b, A_HOME, 0), "not refused")
    leg_rings(b, s, n="call2")
    b.steady(1, call2="ringing-in")


@scenario
def leg_in_given_up(b):
    """The caller hangs up: before it rings, and then whoever says it first."""
    s = line(b)
    c = offer(b)
    n = s.ring(leg="yes")
    s.ended(n, "remote-hangup")
    pause(0.2)
    rings(b, c)         # had been on its way
    b.modem.calls.remove(c)
    b.modem.urc(b.modem.ecpi(c, 133, 16))
    b.steady(1)
    b.is_true(not b.states, "calls: %s" % b.states)
    c, n = leg_rings(b, s)
    s.ended(n, "remote-hangup")
    b.expect()
    calls.Modem.gone(b.modem, c)
    b.steady(1)
    c, n = leg_rings(b, s, n="call2")
    calls.Modem.gone(b.modem, c)
    b.expect()
    s.ended(n, "remote-hangup")
    b.steady(1)
    b.is_true(len(b.states) == 2 and all(e.endswith("(terminated)") for e in b.events if "-> terminated" in e), "events: %s" % b.events)
    nothing_to_service(b, s)


@scenario
def leg_in_never_rings(b):
    """The service has a call, the modem says nothing of it: it does not stand in the way of others for long."""
    s = line(b)
    offer(b)
    s.ring(leg="yes")
    pause(0.2)
    b.is_true(not offer(b, B, 0), "a second one was let in")
    pause(11)
    b.is_true(announce(b, B), "refused")
    b.steady(1, call1="ringing-in")


@scenario
def leg_in_without_word(b):
    """The service is gone before it says that the call is its own: the modem's, like any other."""
    s = line(b)
    c = offer(b)
    s.close()
    rings(b, c)
    b.steady(call1="ringing-in")
    b.done(b.call("call1", "Accept"))
    b.expect(call1="active")
    b.modem.end(c, 16)
    b.expect()


@scenario
def leg_in_second_way(b):
    """The service cannot go on with a call that rings: the object waits for the caller, by either way."""
    s = line(b)
    c, n = leg_rings(b, s)
    s.ended(n, "media-failed", "cs")
    calls.Modem.gone(b.modem, c)
    b.steady(3, call1="ringing-in")
    c = announce(b, A_HOME)
    b.steady(1, call1="ringing-in")
    b.done(b.call("call1", "Accept"))
    b.steady(1, call1="active")
    told_modem(b, "AT+EAIC=0,1,7", "AT+EAIC=0,1,1", "ATA")
    b.modem.end(c, 16)
    b.expect()
    # over IMS once more, accepted in between
    b.modem.commands.clear()
    c, n = leg_rings(b, s, n="call2")
    s.ended(n, "media-failed", "cs")
    calls.Modem.gone(b.modem, c)
    r = b.call("call2", "Accept")
    b.steady(1, call2="ringing-in")
    c = offer(b)
    n = s.ring(leg="yes")
    pause(0.2)
    rings(b, c)
    b.wait(lambda: "ATA" in b.modem.commands, "ATA")
    s.word(n, "active")
    b.done(r)
    b.steady(call2="active")
    told_modem(b, "AT+EAIC=0,1,7", "AT+EAIC=0,1,7", "ATA")
    b.done(b.call("call2", "Hangup"))
    b.steady(1)
    b.is_true(len(b.states) == 2, "calls: %s" % b.states)


@scenario
def leg_ends(b):
    """Whoever says it first, once; the cause of the modem counts when the service is late; an id that stays is hung up."""
    s, n, c = leg_talks(b)
    b.modem.end(c, 17)
    b.expect()
    b.is_true(b.events[-1].endswith("(refused-or-busy)"), "reason: %s" % b.events[-1])
    s.ended(n, "remote-hangup")
    b.steady(1)
    n, c = leg_dials(b, s, "dialing", "active", count=2)
    b.expect(call2="active")
    c.stat = 0
    b.modem.commands.clear()
    s.ended(n, "remote-hangup")
    b.steady(2.5)               # still in the list of the modem, and active there
    told_modem(b)
    b.steady(2)
    told_modem(b, "AT+CHLD=11")
    b.is_true(len(b.states) == 2, "calls: %s" % b.states)
    nothing_to_service(b, s)


@scenario
def leg_ends_late(b):
    """The modem still has a call that is over, in the call list the next one needs: it does not come back."""
    s, n, c = leg_talks(b)
    c.stat = 0
    s.ended(n, "remote-hangup")
    b.expect()
    rings(b, calls.Call(2, True, B.lstrip("+"), 4))
    b.steady(2.7, call2="ringing-in")
    b.is_true("AT+CLCC" in b.modem.commands, "not asked: %s" % b.modem.commands)
    b.steady(2, call2="ringing-in")
    b.is_true("AT+CHLD=11" in b.modem.commands, "not ended: %s" % b.modem.commands)


@scenario
def leg_id_used_again(b):
    """The end was not reported, and the next call has the same id."""
    s, n, c = leg_talks(b)
    b.modem.calls.clear()
    s.ended(n, "remote-hangup")
    b.expect()
    c = announce(b, B)
    b.is_true(c and c.idx == 1, "refused")
    b.steady(call2="ringing-in")
    told_modem(b, "AT+EAIC=0,1,1")
    b.modem.end(c, 16)
    b.expect()
    n, c = leg_dials(b, s, "dialing", "active", count=2)
    b.modem.calls.clear()
    s.ended(n, "remote-hangup")
    b.expect()
    b.modem.commands.clear()
    leg_dials(b, s, "dialing", "active", count=3)
    b.steady(4, call4="active")
    told_modem(b, "ATD%s;" % A)


@scenario
def leg_hangup(b):
    """At the modem, which may refuse, and take its time; asked twice; by HangupAll and HangupAndAccept."""
    s, n, c = leg_talks(b)
    b.modem.fail["+CHLD=11"] = "+CME ERROR: 100"
    b.done(b.call("call1", "Hangup"))
    b.expect()
    told_modem(b, "AT+CHLD=11", "AT+CHUP")
    s.ended(n, "local-hangup")
    b.steady(1)
    b.modem.fail.clear()
    for i, how in enumerate(("Hangup", "HangupAll", "HangupAndAccept"), 2):
        name = "call%d" % i
        n, c = leg_dials(b, s, "dialing", "active", count=i)
        b.expect(**{name: "active"})
        b.modem.commands.clear()
        b.modem.hold = {"+CHLD=11"}
        b.modem.progress = False        # the reply is all there is
        r = b.call(name, how) if how == "Hangup" else b.voice(how)
        b.wait(lambda: "AT+CHLD=11" in b.modem.commands, "a command")
        r2 = b.call(name, "Hangup")
        b.steady(1, **{name: "active"})
        b.is_true(not r and not r2, "did not wait")
        b.modem.release()
        b.modem.progress = True
        b.done(r)
        b.done(r2)
        b.expect()
        told_modem(b, "AT+CHLD=11")
        s.ended(n, "local-hangup")
        b.modem.urc(b.modem.ecpi(c, 133, 16))
        b.steady(4)
        told_modem(b, "AT+CHLD=11")
    nothing_to_service(b, s)


@scenario
def leg_hold(b):
    """The service holds it: AT+CHLD=2 is refused by the modem."""
    s, n, c = leg_talks(b)
    r = b.voice("HoldAndAccept")
    i = switched(b, s, 1, from_=n)
    b.modem.urc(b.modem.ecpi(c, b.modem.set(c, 1)))
    b.steady(1, call1="active")
    s.word(n, "held")
    finish(s, i)
    b.done(r)
    b.steady(call1="held")
    r = b.voice("HangupAndAccept")
    i = switched(b, s, 2, to=n)
    s.word(n, "active")
    finish(s, i)
    b.done(r)
    b.modem.set(c, 0)
    b.steady(call1="active")
    r = b.voice("HoldAndAccept")
    i = switched(b, s, 3, from_=n)
    finish(s, i, False)
    error(b, r, "held")
    b.steady(1, call1="active")
    told_modem(b)
    b.modem.end(c, 16)
    b.expect()


@scenario
def leg_second_in(b):
    """ATA waits until the other one is held; then the two change places, and each is hung up by its id."""
    s, n1, c1 = leg_talks(b)
    c2, n2 = leg_waits(b, s)
    b.is_true(offer(b, "+4930123403", idx=3) is None, "a third one was let in")
    b.modem.commands.clear()
    r = b.voice("HoldAndAccept")
    i = switched(b, s, 1, from_=n1)
    b.steady(1, call1="active", call2="waiting")
    error(b, b.voice("HoldAndAccept"), "under way")
    told_modem(b)
    s.word(n1, "held")
    finish(s, i)
    b.wait(lambda: "ATA" in b.modem.commands, "ATA")
    s.word(n2, "active")
    b.done(r)
    b.steady(1, call1="held", call2="active")
    error(b, b.dial("+4930123403"), "two calls")
    swap(b, s, 2, n2, n1, call1="active", call2="held")
    b.modem.commands.clear()
    b.done(b.call("call1", "Hangup"))
    s.ended(n1, "local-hangup")
    b.steady(1, call2="held")
    r = b.voice("HoldAndAccept")
    i = switched(b, s, 3, to=n2)
    s.word(n2, "active")
    finish(s, i)
    b.done(r)
    b.steady(1, call2="active")
    b.done(b.call("call2", "Hangup"))
    b.steady(1)
    told_modem(b, "AT+CHLD=11", "AT+CHLD=12")
    nothing_to_service(b, s)


@scenario
def leg_second_in_first_hung_up(b):
    """HangupAndAccept: the same with the end of the first one."""
    s, n1, c1 = leg_talks(b)
    c2, n2 = leg_waits(b, s)
    b.modem.commands.clear()
    r = b.voice("HoldAndAccept")
    i = switched(b, s, 1, from_=n1)
    s.word(n1, "held")
    finish(s, i)
    b.wait(lambda: "ATA" in b.modem.commands, "ATA")
    s.word(n2, "active")
    b.done(r)
    b.expect(call1="held", call2="active")
    s.ended(n1, "remote-hangup")
    b.modem.end(c1, 16, ring=False)
    b.steady(1, call2="active")
    c3, n3 = leg_waits(b, s, A, "call3", 1)
    b.modem.commands.clear()
    r = b.voice("HangupAndAccept")
    i = switched(b, s, 2, from_=n2, end="yes")
    b.steady(0.5, call2="active", call3="waiting")
    told_modem(b)
    s.ended(n2, "local-hangup")
    b.modem.end(c2, 16, own=True, ring=False)
    finish(s, i)
    b.wait(lambda: "ATA" in b.modem.commands, "ATA")
    s.word(n3, "active")
    b.done(r)
    b.steady(1, call3="active")
    told_modem(b, "ATA")


@scenario
def leg_second_in_not_held(b):
    """The other side does not let itself be held: the caller goes on waiting, and may get his turn later."""
    s, n1, c1 = leg_talks(b)
    c2, n2 = leg_waits(b, s)
    b.modem.commands.clear()
    r = b.voice("HoldAndAccept")
    finish(s, switched(b, s, 1, from_=n1), False)
    error(b, r, "could not be held")
    b.steady(1, call1="active", call2="waiting")
    told_modem(b)
    r = b.voice("HoldAndAccept")
    i = switched(b, s, 2, from_=n1)
    # the other one hangs up meanwhile
    s.ended(n1, "remote-hangup")
    finish(s, i, False)
    b.modem.end(c1, 16, ring=False)
    b.wait(lambda: "ATA" in b.modem.commands, "ATA")
    s.word(n2, "active")
    b.done(r)
    b.steady(1, call2="active")
    told_modem(b, "ATA")


@scenario
def leg_second_in_gives_up(b):
    """While the first one is being held: that one gets the sound back, and nobody is answered."""
    s, n1, c1 = leg_talks(b)
    c2, n2 = leg_waits(b, s)
    b.modem.commands.clear()
    r = b.voice("HoldAndAccept")
    i = switched(b, s, 1, from_=n1)
    s.ended(n2, "remote-hangup", "cs")      # nor does it wait for a circuit switched one beside the other
    calls.Modem.gone(b.modem, c2)
    s.word(n1, "held")
    finish(s, i)
    error(b, r, "has ended")
    i = switched(b, s, 2, to=n1)
    s.word(n1, "active")
    finish(s, i)
    b.steady(1, call1="active")
    told_modem(b)


@scenario
def leg_second_in_refused(b):
    """By its id, and never by a command that could end the other one."""
    s, n1, c1 = leg_talks(b)
    c2, n2 = leg_waits(b, s)
    b.modem.commands.clear()
    b.done(b.call("call2", "Hangup"))
    s.ended(n2, "local-hangup")
    b.steady(1, call1="active")
    told_modem(b, "AT+CHLD=12")
    c3, n3 = leg_waits(b, s, "+4930123403", "call3")
    b.modem.commands.clear()
    b.modem.fail["+CHLD=12"] = "+CME ERROR: 100"
    r = b.call("call3", "Hangup")
    s.told("hangup", n3)
    s.ended(n3, "local-hangup")
    calls.Modem.gone(b.modem, c3)
    b.done(r)
    b.steady(4, call1="active")
    told_modem(b, "AT+CHLD=12")


@scenario
def leg_second_in_first_ends(b):
    """Then it is a ringing call like any other."""
    s, n1, c1 = leg_talks(b)
    c2, n2 = leg_waits(b, s)
    s.ended(n1, "remote-hangup")
    b.modem.end(c1, 16, ring=False)
    b.steady(1, call2="ringing-in")
    b.modem.commands.clear()
    r = b.call("call2", "Accept")
    b.wait(lambda: "ATA" in b.modem.commands, "ATA")
    s.word(n2, "active")
    b.done(r)
    b.steady(1, call2="active")
    b.is_true(not s.all("switch"), "switch")


@scenario
def leg_second_out(b):
    """The first one is held, then the modem dials; a caller has no chance beside two; HangupAll ends both by their ids."""
    s, n1, c1 = leg_talks(b)
    r = b.dial(B)
    i = switched(b, s, 1, from_=n1)
    pause(0.3)
    b.is_true(not s.all("dial")[1:] and not dialled(b), "dialled before the first one was held")
    s.word(n1, "held")
    finish(s, i)
    n2 = s.dialled(2)
    s.word(n2, "leg")
    b.done(r)
    b.modem.legs.add(2)
    b.is_true(offer(b, "+4930123403", idx=3) is None, "a third one was let in")
    s.word(n2, "dialing")
    s.word(n2, "ringing")
    b.expect(call1="held", call2="ringing-out")
    error(b, b.voice("HoldAndAccept"), "set up")
    s.word(n2, "active")
    b.steady(1, call1="held", call2="active")
    b.is_true(dialled(b) == [B], "dialled %s" % dialled(b))
    swap(b, s, 2, n2, n1, call1="active", call2="held")
    b.modem.commands.clear()
    b.done(b.voice("HangupAll"))
    b.steady(1)
    told_modem(b, "AT+CHLD=11", "AT+CHLD=12")
    nothing_to_service(b, s)


@scenario
def leg_second_out_fails(b):
    """Never circuit switched beside the other one."""
    s, n1, c1 = leg_talks(b)
    finish_held = lambda i: (s.word(n1, "held"), finish(s, i))
    r = b.dial(B)
    finish_held(switched(b, s, 1, from_=n1))
    s.ended(s.dialled(2), "error", "cs")
    error(b, r, "ended")
    b.steady(1, call1="held")
    b.is_true(not dialled(b), "dialled %s" % dialled(b))
    r = b.dial(B)
    n2 = s.dialled(3)
    s.word(n2, "leg")
    b.done(r)
    s.word(n2, "dialing")
    b.expect(call1="held", call3="dialing")
    s.ended(n2, "busy", "cs")
    b.modem.end(b.modem.calls[1], 17, ring=False)
    b.steady(1, call1="held")
    b.is_true(dialled(b) == [B], "dialled %s" % dialled(b))


@scenario
def leg_two_and_emergency(b):
    """Both end, at once and without a command that waits, also while one of them is about to be answered."""
    s, n1, c1 = leg_talks(b)
    c2, n2 = leg_waits(b, s)
    b.modem.commands.clear()
    r = b.voice("HoldAndAccept")
    i = switched(b, s, 1, from_=n1)
    start = time.monotonic()
    e = b.dial("112")
    b.wait(lambda: dialled(b), "ATD", 1)
    b.is_true(time.monotonic() - start < 0.3, "after %.1f s" % (time.monotonic() - start))
    b.done(e)
    s.told("hangup", n1)
    s.told("hangup", n2)
    s.word(n1, "held")
    finish(s, i)
    error(b, r, "ended")
    s.ended(n1, "local-hangup")
    s.ended(n2, "local-hangup")
    b.steady(5, call3="dialing")
    told_modem(b, "ATD112;")


@scenario
def leg_two_service_gone(b):
    """Both are the modem's, and hung up there."""
    s, n1, c1 = leg_talks(b)
    c1.stat = 0
    c2, n2 = leg_waits(b, s)
    r = b.voice("HoldAndAccept")
    switched(b, s, 1, from_=n1)
    b.modem.commands.clear()
    s.close()
    error(b, r, "gone")
    b.steady(3, call1="active", call2="waiting")
    told_modem(b)
    b.done(b.call("call2", "Hangup"))
    b.done(b.call("call1", "Hangup"))
    b.expect()
    told_modem(b, "AT+CHLD=12", "AT+CHLD=11")


@scenario
def leg_two_moved(b):
    """A handover takes both along."""
    s, n1, c1 = leg_talks(b)
    c2, n2 = leg_waits(b, s)
    r = b.voice("HoldAndAccept")
    i = switched(b, s, 1, from_=n1)
    s.word(n1, "held")
    finish(s, i)
    b.wait(lambda: "ATA" in b.modem.commands, "ATA")
    s.word(n2, "active")
    b.done(r)
    c1.stat, c2.stat = 1, 0
    s.word(n1, "moved")
    s.word(n2, "moved")
    b.steady(1, call1="held", call2="active")
    b.modem.commands.clear()
    b.done(b.voice("HoldAndAccept"))
    b.expect(call1="active", call2="held")
    told_modem(b, "AT+CHLD=2")
    b.is_true(len(s.all("switch")) == 1, "asked the service")


@scenario
def leg_tones(b):
    s, n, c = leg_talks(b)
    b.done(b.request(next(p for p, x in b.paths.items() if x == "call1"), MM + ".Call", "SendDtmf", GLib.Variant("(s)", ("5",))))
    told_modem(b, "AT+VTS=5")
    nothing_to_service(b, s)


@scenario
def leg_alone(b):
    """No other call beside it while it is set up, and none on the other SIM card: neither out nor in."""
    s = line(b)
    n, c = leg_dials(b, s, "dialing", "ringing")
    b.expect(call1="ringing-out")
    error(b, b.dial(B), "second call")
    b.modem.commands.clear()
    b.is_true(offer(b, B, 0, 2) is None and b.modem.commands[-1].startswith("AT+EAIC=1,2,"), "let in: %s" % b.modem.commands)
    s.word(n, "active")
    b.expect(call1="active")
    b.use(2)
    b.modem.primary = "1"
    b.modem.commands.clear()
    error(b, b.dial(B), "other SIM")
    b.is_true(not announce(b, B), "a call on the other SIM card was let in")
    told_modem(b, "AT+EAIC=1,1,1")
    b.steady(call1="active")
    b.is_true(len(s.all("dial")) == 1, "dial: %s" % s.all("dial"))
    b.use(1)
    s.ended(n, "remote-hangup")
    b.modem.end(c, 16)
    b.expect()
    b.use(2)
    b.modem.commands.clear()
    b.done(b.dial(B))
    b.is_true(dialled(b) == [B], "dialled %s" % dialled(b))


def emergency_beside(b, here, other):
    """A call with a leg on the SIM card "here", an emergency call on "other": ATD at once, and the service ends the call."""
    s = line(b, here)
    b.modem.primary = "1"
    n, c = leg_dials(b, s, "dialing", "active")
    b.expect(call1="active")
    b.modem.commands.clear()
    b.use(other)
    b.modem.primary = "1"
    b.modem.commands.clear()
    start = time.monotonic()
    r = b.dial("112")
    b.wait(lambda: dialled(b), "ATD", 1)
    b.is_true(time.monotonic() - start < 0.3, "after %.1f s" % (time.monotonic() - start))
    b.done(r)
    s.told("hangup", n)
    s.ended(n, "local-hangup")
    b.steady(5, call2="dialing")         # and no late command that could end it
    told_modem(b, "ATD112;")
    if here != other:
        b.use(here)
        told_modem(b)


@scenario
def leg_emergency(b):
    emergency_beside(b, 1, 1)


@scenario
def leg_emergency_other_sim(b):
    emergency_beside(b, 1, 2)


@scenario
def leg_emergency_other_sim_reversed(b):
    emergency_beside(b, 2, 1)


@scenario
def leg_emergency_both_registered(b):
    """Both SIM cards could make calls over IMS."""
    line(b, 2)
    emergency_beside(b, 1, 2)
    b.use(2)
    b.is_true(not b.services[0].all("dial"), "dial: %s" % b.services[0].got)


@scenario
def leg_emergency_waits_for_nothing(b):
    """While the modem owes the reply to a command for the call; and once more when it still had the call."""
    s = line(b)
    c, n = leg_rings(b, s)
    b.modem.hold = {"A"}
    r = b.call("call1", "Accept")
    b.wait(lambda: "ATA" in b.modem.commands, "ATA")
    b.modem.hold = set()
    b.modem.fail["D112;"] = "+CME ERROR: 100"
    b.modem.commands.clear()
    start = time.monotonic()
    e = b.dial("112")
    b.wait(lambda: dialled(b), "ATD", 2)
    b.is_true(time.monotonic() - start < 0.6, "after %.1f s" % (time.monotonic() - start))
    s.told("hangup", n)
    b.modem.fail.clear()
    b.wait(lambda: len(dialled(b)) == 2, "ATD once more", 2)
    b.done(e)
    b.steady(1, call2="dialing")
    b.is_true(r, "Accept still waits")
    told_modem(b, "ATD112;", "ATD112;")


@scenario
def leg_service_gone(b):
    """In each part of a call: it is the modem's then, and ends when the modem says so."""
    for i, words in enumerate(((), ("dialing",), ("dialing", "ringing"), ("dialing", "active"), ("dialing", "active", "held")), 1):
        s = line(b)
        name = "call%d" % i
        n, c = leg_dials(b, s, *words)
        c.stat = {"active": 0, "held": 1, "ringing": 3}.get((words or ("",))[-1], 2)
        want = {0: "active", 1: "held", 2: "dialing", 3: "ringing-out"}[c.stat]
        b.expect(**{name: want})
        b.modem.commands.clear()
        s.close()
        b.steady(3, **{name: want})
        told_modem(b)
        if i % 2:
            b.modem.end(c, 16)
        else:
            b.done(b.call(name, "Hangup"))
            told_modem(b, "AT+CHLD=11")
        b.expect()
        b.steady(1)
    s = line(b)
    c, n = leg_rings(b, s, n="call6")
    s.close()
    b.steady(3, call6="ringing-in")
    calls.Modem.gone(b.modem, c)
    b.expect()
    b.is_true(len(b.states) == 6, "calls: %s" % b.states)


@scenario
def leg_bearer_lost(b):
    s, n, c = leg_talks(b)
    c.stat = 0
    b.slots[1].gone("ims")
    b.wait(lambda: s.all("stop"), "stop")
    b.steady(call1="active")
    b.modem.end(c, 16)
    b.expect()


@scenario
def leg_moved(b):
    """An answered call goes to the circuit switched side: the same object and id, held at the modem from then on."""
    s, n, c = leg_talks(b)
    c.stat = 0
    s.word(n, "moved")
    b.steady(call1="active")
    b.done(b.voice("HoldAndAccept"))
    b.expect(call1="held")
    b.is_true(not s.all("switch"), "asked the service")
    b.done(b.call("call1", "Hangup"))
    b.steady(1)
    told_modem(b, "AT+CHLD=2", "AT+CHLD=11")


@scenario
def leg_client_forgets(b):
    s, n, c = leg_talks(b)
    path = next(p for p, x in b.paths.items() if x == "call1")
    b.done(b.request(b.path, MM + ".Modem.Voice", "DeleteCall", GLib.Variant("(o)", (path,))))
    pause(4)
    told_modem(b, "AT+CHLD=11")
    s.ended(n, "local-hangup")
    b.dial(B)
    s.dialled(2)


@scenario
def leg_sound(b):
    """The identities of the bearers: of the PDN with the session, of the one for the sound as soon as the modem has it."""
    s = line(b)
    m, cid = b.modem, b.ims_pdn().cid
    b.is_true(s.now["ebi"] == "5", "session: %s" % s.now)

    def net(count, *want):
        b.wait(lambda: len(s.all("net")) >= count, "net %d" % count, 3)
        got = [(x["id"], x.get("ebi"), x.get("voice-ebi")) for x in s.all("net")]
        b.is_true(got == [("0", "5", x) for x in want], "net: %s" % got)
    pause(3)
    b.is_true(not [x for x in m.commands if "CONTRDP" in x or "CGACT" in x] and not s.all("net"), "asked without a call: %s" % m.commands)
    c, n = leg_rings(b, s)
    m.hold = {"A"}
    r = b.call("call1", "Accept")
    b.wait(lambda: "ATA" in m.commands, "ATA")
    m.dedicated = {11: (9, 8), 10: (cid, 7)}
    m.urc("+CGEV: NW ACT 9, 11, 0")                 # another PDN
    m.urc("+CGEV: NW ACT %d, 10, 0" % cid)
    net(1, "7")                                     # and ATA has no reply yet
    s.word(n, "active")
    b.done(r)
    m.release()
    m.dedicated = {}
    m.urc("+CGEV: NW DEACT 9, 11, 0")
    m.urc("+CGEV: NW DEACT %d, 10, 0" % cid)
    net(2, "7", None)
    # known in the other reply only
    m.pdns[10] = m.pdns[cid]
    m.details = lambda p: '+CGCONTRDP: 10,6,"ims"'
    m.urc("+CGEV: NW ACT %d,10,0" % cid)
    net(3, "7", None, "6")
    m.urc("+CGEV: ME DEACT %d,10,0" % cid)
    net(4, "7", None, "6", None)
    del m.pdns[10]
    s.ended(n, "remote-hangup")
    m.end(c, 16)
    b.expect()


@scenario
def leg_sound_next_call(b):
    """The modem does not say that the bearer is gone after a call. The next one has the same id, and another identity."""
    s = line(b)
    m, cid = b.modem, b.ims_pdn().cid

    def net(*want):
        b.wait(lambda: len(s.all("net")) >= len(want), "net %d" % len(want), 3)
        pause(0.3)
        got = [x.get("voice-ebi") for x in s.all("net")]
        b.is_true(got == list(want), "net: %s" % got)

    def act(ebi):
        m.dedicated = {10: (cid, ebi)}
        m.urc("+CGEV: NW ACT %d, 10, 0" % cid)
    n, c = leg_dials(b, s, "dialing", "ringing")
    act(7)
    net("7")
    s.word(n, "active")
    act(7)                                          # again during the call
    net("7", None, "7")
    m.dedicated = {}
    s.ended(n, "remote-hangup")
    m.end(c, 16)
    net("7", None, "7", None)
    c, n = leg_rings(b, s, n="call2")
    act(8)
    net("7", None, "7", None, "8")


@scenario
def leg_call_list(b):
    """There is no list of the calls at the modem: it is not asked for, and nothing is lost."""
    s, n, c = leg_talks(b)
    b.modem.commands.clear()
    b.modem.urc("NO CARRIER")                       # has the calls compared
    b.steady(3, call1="active")
    s.ended(n, "remote-hangup")
    b.modem.end(c, 16)
    b.expect()
    b.modem.commands.clear()
    c, n = leg_rings(b, s, n="call2")
    b.steady(4.5, call2="ringing-in")               # and every 2 s
    b.is_true("AT+CLCC" not in b.modem.commands, "asked: %s" % b.modem.commands)
    b.modem.end(c, 16)
    s.ended(n, "remote-hangup")
    b.expect()
    rings(b, b.modem.add(True, B.lstrip("+"), 4))   # and with the next call as ever
    b.steady(2.5, call3="ringing-in")
    b.is_true("AT+CLCC" in b.modem.commands, "not asked: %s" % b.modem.commands)


@scenario
def leg_sound_unreported(b):
    """The messages are off for some seconds after the phone has slept: looked for when the call is there. With the
    service the call is the modem's, and the next service asks for its own calls only."""
    s = line(b)
    b.modem.dedicated = {10: (b.ims_pdn().cid, 7)}
    c, _ = leg_rings(b, s)
    b.wait(lambda: s.all("net"), "net")
    b.is_true(s.all("net")[0]["voice-ebi"] == "7" and b.modem.commands.count("AT+CGSCONTRDP") == 1, "net: %s" % s.all("net"))
    s.close()
    b.modem.end(c, 16)
    b.expect()
    s = line(b)
    pause(0.5)
    b.is_true(s.now["ebi"] == "5" and not s.all("net"), "again: %s" % s.got)
    leg_rings(b, s, n="call2")
    b.wait(lambda: s.all("net"), "net")
    b.is_true(s.all("net")[0]["voice-ebi"] == "7", "net: %s" % s.all("net"))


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
