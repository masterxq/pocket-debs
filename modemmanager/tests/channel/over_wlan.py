# SPDX-License-Identifier: GPL-2.0-or-later
"""Wi-Fi calling: scenarios for run.py, which has the modem and the stand-in for imsd. Tunnel stands in for imsd-epdg.

What counts: one registration at any time, the order of the steps at a move, no bearer for IMS on LTE once the registration over
WLAN is there (registered() looks at that) and none given up before, and that calls, also emergency calls, are not disturbed. The file "wlan" in the
directory of the settings is the WLAN, with its level."""

import time

import __main__ as base
from __main__ import AUTN, IFACE, MM, RAND, Failed, GLib, Service, imsi, os, over_ims, pause, re

SCENARIOS = {}
V4, V6 = "10.9.8.7", "2001:db8:77::5"
UP = {"state": "up", "dev": "ims-wlan1", "address": V4, "address6": V6, "pcscf": "10.9.0.2,fd00:1::2,fd00:1::3", "mtu": 1280, "epdg": "192.0.2.1"}
OFF = ['AT+EWIFIASC="wlan0",0,"","","",0', 'AT+EWIFIEN="wlan0",0', "AT+EWFCP=0", "AT+EIMSCFG=1,0,0,0,0,1"]


def scenario(f):
    f.setup = {"tunnel_installed": True}
    SCENARIOS[f.__name__] = f
    return f


def setup(**kw):
    def add(f):
        f.setup.update(kw)
        return f
    return add


class Tunnel(Service):
    magic, name = "imsd-tunnel", "wlan"

    def wants(self, want, seconds=5):
        try:
            self.b.wait(lambda: self.all("connect") and self.all("connect")[-1]["want"] == want, "", seconds)
        except Failed:
            raise Failed("tunnel wanted: %s, expected %s" % ([m["want"] for m in self.all("connect")], want)) from None
        self.now = self.all("connect")[-1]
        return self.now

    def says(self, **fields):
        self.send("tunnel", self.now["generation"], **fields)

    def up(self, **fields):
        self.says(**{**UP, "dev": "ims-wlan%d" % self.slot, **fields})

    def down(self, reason="none", retry=0):
        self.says(state="down", reason=reason, retry=retry)


def wlan(b, level):
    path = b.root + "/wlan"
    if level is None:
        os.path.exists(path) and os.unlink(path)
        return
    with open(path + ".new", "w") as f:
        f.write(str(level))
    os.rename(path + ".new", path)


def desire(b, on, slot=1, wait=True):
    r = b.request(b.modems[slot], IFACE, "SetVowifiDesired", GLib.Variant("(b)", (on,)))
    if wait:
        b.done(r)
    return r


def shows(b, registration, reason="none", slot=1, seconds=5, voice="no", supported=None):
    def now():
        p = b.ims(slot)
        return p["VowifiRegistration"], p["VowifiReason"], p["VowifiVoice"]
    try:
        b.wait(lambda: now() == (registration, reason, voice) and supported in (None, b.ims(slot)["VowifiSupported"]), "", seconds)
    except Failed as e:
        if "ended" in str(e):
            raise
        raise Failed("Wi-Fi calling: expected %s, got %s" % ((registration, reason, voice), now())) from None


def radio(b, on, wait=True):
    r = b.request(b.modems[1], MM + ".Modem", "Enable", GLib.Variant("(b)", (on,)))
    if wait:
        b.wait(lambda: r, "Enable", 20)
        b.is_true(r[0] == "ok", "Enable: %s" % r)
    return r


def sessions(s):
    return [m["access"].replace("lte-fdd", "lte") for m in s.all("session")]


def about_wlan(b, slot=1):
    return b.sent(slot, r"AT\+(EWIFI|EWFCP|EIMSCFG=1,0,1|EIMSCFG=1,0,0)")


def begin(b, level=None, slot=1, kind=Service, volte=True):
    """Both wanted, and registered over LTE."""
    if level is not None:
        wlan(b, level)
    if volte:
        b.desire(True, slot)
    desire(b, True, slot)
    t = Tunnel(b, slot)
    b.services.append(t)
    b.wait(lambda: os.path.exists("%s/sim%d" % (b.channel, slot)), "socket")
    s = kind(b, slot)
    b.services.append(s)
    if volte:
        s.session()
        registered(b, s, slot)
    return s, t


def registered(b, s, slot=1, seconds=5):
    s.status("yes", "yes", until=int(time.clock_gettime(time.CLOCK_BOOTTIME) * 1000) + 600000)
    if getattr(s, "level", None):
        s.ready()
    voice = "yes" if getattr(s, "level", None) else "no"
    if s.now.get("access") == "wlan":
        shows(b, "yes", slot=slot, voice=voice, supported="yes", seconds=seconds)
        b.shows("no", "none", slot)
        b.wait(lambda: not b.ims_pdn(slot), "end of the bearer for IMS on LTE", 3)
    else:
        b.shows("yes", "none", slot, voice=voice, seconds=seconds)
        b.is_true(b.ims(slot)["VowifiRegistration"] != "yes", "registered twice: %s" % b.ims(slot))


def on_wlan(b, level=-60, slot=1, kind=Service, volte=True):
    """The usual way to a registration over WLAN."""
    s, t = begin(b, level, slot, kind, volte)
    n = len(s.all("session"))
    t.wants("yes")
    t.up()
    m = s.session(count=n + 1)
    b.is_true(m.get("access") == "wlan", "session: %s" % m)
    registered(b, s, slot)
    b.use(slot)
    return s, t


# ---- there and back

@scenario
def wlan_there_and_back(b):
    """The registration over LTE goes on until the tunnel is up, and the one over WLAN until the bearer on LTE is."""
    b.internet()
    s, t = begin(b)
    lte = s.now
    masks = {re.search("type=(\\w+)", c).group(1): int(re.search(r"bearer_bitmask=(\d+)", c).group(1)) for c in b.sent(1, r'AT\+EAPNSET=".*",2,')}
    b.is_true(masks == {"default": 0x7ffdffff, "ims": 0x7fffffff}, "WLAN only for the APN of IMS: %s" % masks)
    shows(b, "no", "no-network")
    b.is_true(t.wants("no")["imsi"] == imsi(1), "connect: %s" % t.now)
    wlan(b, -60)
    c = t.wants("yes")
    b.is_true({k: v for k, v in c.items() if k not in ("type", "generation")} ==
              {"imsi": imsi(1), "mcc": "001", "mnc": "01", "imei": base.IMEI, "apn": "ims", "want": "yes"}, "connect: %s" % c)
    shows(b, "pending")
    t.says(state="connecting")
    t.ask(7)
    b.is_true(t.answer(7)["result"] == "ok" and t.answer(7)["res"] == base.RES, "card: %s" % t.all("aka-result"))
    pause(0.5)
    b.is_true(b.ims_pdn() and not s.all("stop"), "the one over LTE has ended before there is a tunnel")
    t.up()
    m = s.session(count=2)
    stop = s.all("stop")
    b.is_true([(x["reason"], x["network"], x["generation"]) for x in stop] == [("bearer-lost", "no", lte["generation"])], "stop: %s" % stop)
    b.is_true(m["generation"] > lte["generation"] and "ebi" not in m, "session: %s" % m)
    b.is_true([m[k] for k in ("access", "dev", "address", "pcscf", "service", "imsi", "emergency")] ==
              ["wlan", "ims-wlan1", V6, "fd00:1::2,fd00:1::3", "yes", imsi(1), "115,123"], "session: %s" % m)
    b.is_true(b.slots[1].in_front() and b.ims_pdn(), "modem: %s" % b.slots[1].wlan)
    b.is_true(not base.device(lte["dev"])["addresses"], "the address of LTE is still in use")
    shows(b, "pending")
    b.shows("no", "none")
    s.send("net", m["generation"], id=5)
    b.wait(lambda: s.all("net"), "net")
    b.is_true([s.all("net")[-1].get(k) for k in ("id", "service", "access", "ebi")] == ["5", "yes", "wlan", None], "net: %s" % s.all("net"))
    s.ask(3)
    b.is_true(s.answer(3)["result"] == "ok", "card")
    registered(b, s)

    pause(9)        # two moves are 10 s apart
    order = []
    s.on = lambda x: order.append((x["type"], bool(b.ims_pdn()), t.now["want"]))
    t.on = lambda x: order.append((x["want"], bool(b.ims_pdn())))
    wlan(b, -86)
    pause(1.5)
    b.is_true(not b.ims_pdn(), "too early")
    lte = s.session(count=3)
    b.is_true(lte["access"] == "lte-fdd" and lte["dev"].startswith("ccmni"), "session: %s" % lte)
    b.is_true(len(s.all("stop")) == 1, "a stop before the new generation: %s" % s.all("stop"))
    t.wants("no")
    # sent one right after the other, over two sockets
    b.is_true(sorted(x[0] for x in order[:2]) == ["no", "session"] and all(x[1] for x in order[:2]), "order: %s" % order)
    t.down()
    registered(b, s)
    b.wait(lambda: about_wlan(b)[-2:] == OFF[:2], "WLAN gone for the modem")
    b.is_true(b.slots[1].wlan["EWFCP"] == 1, "modem: %s" % b.slots[1].wlan)


@scenario
def wlan_levels(b):
    """Nothing happens between the levels, and what does not last does not count."""
    s, t = begin(b, -78)
    pause(4)
    t.wants("no")
    shows(b, "no")
    wlan(b, -70)
    pause(1)
    wlan(b, -80)
    pause(3)
    b.is_true(all(m["want"] == "no" for m in t.all("connect")), "tunnel wanted")
    wlan(b, -75)
    t.wants("yes")
    t.up()
    s.session(count=2)
    registered(b, s)
    wlan(b, -85)
    pause(12)
    b.is_true(sessions(s) == ["lte", "wlan"], "sessions: %s" % sessions(s))


@scenario
def wlan_away(b):
    """Out of reach: a moment without it is not the end, more is."""
    s, t = on_wlan(b)
    t.says(state="suspended")
    b.wait(lambda: s.all("net") and s.all("net")[-1]["service"] == "no", "no service")
    t.up()
    b.wait(lambda: s.all("net")[-1]["service"] == "yes" and s.all("net")[-1]["access"] == "wlan", "service")
    b.is_true(len(s.all("session")) == 2, "another session")
    t.says(state="suspended")
    wlan(b, None)
    start = time.monotonic()
    m = s.session(count=3)
    b.is_true(m["access"] == "lte-fdd", "session: %s" % m)
    b.is_true(time.monotonic() - start < 5, "%.1f s" % (time.monotonic() - start))
    b.is_true(s.all("stop")[-1]["network"] == "no", "stop: %s" % s.all("stop"))
    t.wants("no")
    registered(b, s)
    shows(b, "no", "no-network", supported="yes")


@scenario
def wlan_tunnel_lost(b):
    """The gateway ends the tunnel: LTE at once, and WLAN again only after a while."""
    s, t = on_wlan(b)
    start = time.monotonic()
    t.down("tunnel-lost", 1)
    s.session(count=3)
    b.is_true(time.monotonic() - start < 3, "%.1f s" % (time.monotonic() - start))
    registered(b, s)
    shows(b, "pending")         # it is tried again at once
    t.says(state="connecting")
    t.down("epdg-unreachable", 30)
    shows(b, "no", "epdg-unreachable")
    t.says(state="connecting")
    t.up()
    b.is_true(s.session(count=4).get("access") == "wlan" and time.monotonic() - start > 9.5, "after %.1f s" % (time.monotonic() - start))
    b.is_true(t.all("connect")[-1]["want"] == "yes" and len(t.all("connect")) == 2, "connect: %s" % t.all("connect"))


@scenario
def wlan_other_address(b):
    """Another tunnel without one between: another generation, no way over LTE."""
    s, t = on_wlan(b)
    t.up(address6="2001:db8:77::6")
    m = s.session(count=3)
    b.is_true((m["access"], m["address"]) == ("wlan", "2001:db8:77::6") and len(s.all("stop")) == 1, "session: %s" % m)
    t.up(address6="2001:db8:77::6")
    pause(0.5)
    b.is_true(len(s.all("session")) == 3, "again")


@scenario
def wlan_refused(b):
    """No tunnel: the reason is shown, and LTE goes on without noticing."""
    s, t = begin(b, -60)
    t.wants("yes")
    for reason, supported in ("epdg-unreachable", "unknown"), ("not-provisioned", "no"), ("sim-rejected", "unknown"), ("registration-rejected", "unknown"):
        t.says(state="connecting")
        t.down(reason, 1200)
        shows(b, "no", reason, supported=supported)
    b.is_true(len(s.all("session")) == 1 and not s.all("stop") and b.activations() == 1, "LTE disturbed")
    b.shows("yes", "none")


@scenario
def wlan_ipv4_or_nothing(b):
    s, t = begin(b, -60)
    t.wants("yes")
    t.up(pcscf="10.9.0.2")
    m = s.session(count=2)
    b.is_true((m["address"], m["pcscf"]) == (V4, "10.9.0.2"), "session: %s" % m)


@scenario
def wlan_without_pcscf(b):
    s, t = begin(b, -60)
    t.wants("yes")
    t.up(pcscf="")
    t.wants("no")
    shows(b, "pending")         # another tunnel can have one
    b.is_true(len(s.all("session")) == 1 and t.open, "session: %s" % s.all("session"))


@scenario
def wlan_wrong_words(b):
    for i, text in enumerate(("state=up\naddress=1\n", "state=down\nreason=bad\nretry=0\n", "state=what\n")):
        if not i:
            s, t = begin(b, -60)
        else:
            t = Tunnel(b)
            b.services.append(t)
        t.wants("yes")
        t.raw("imsd-tunnel 1 tunnel 1 %d\n%s" % (t.now["generation"], text))
        b.wait(lambda: not t.open, "closed: " + text)
    b.shows("yes", "none")


@scenario
def wlan_not_registered(b):
    """The operator takes the tunnel and not the registration: back to LTE, and WLAN is left alone."""
    s, t = begin(b, -60)
    t.wants("yes")
    t.up()
    s.session(count=2)
    start = time.monotonic()
    s.status("no", reason="registration-rejected")
    s.session(count=3)
    b.is_true(time.monotonic() - start < 4, "%.1f s" % (time.monotonic() - start))
    t.wants("no")
    registered(b, s)
    shows(b, "pending")         # soon once more, over another tunnel
    pause(12)
    b.is_true(sessions(s) == ["lte", "wlan", "lte"], "sessions: %s" % sessions(s))
    t.wants("yes", 60)
    t.up()
    s.session(count=4)
    s.status("no", reason="registration-rejected")
    s.session(count=5)
    t.wants("no")
    registered(b, s)
    shows(b, "no", "registration-rejected")


@scenario
def wlan_silent_pcscf(b):
    """Nobody answers over the tunnel: the bearer on LTE is not given up before, and the way back does not take half a minute."""
    s, t = begin(b, -60)
    t.wants("yes")
    t.up()
    s.session(count=2)
    start = time.monotonic()
    pause(8)
    b.is_true(b.ims_pdn() and b.activations() == 1, "bearer given up")
    s.session(count=3)
    b.is_true(time.monotonic() - start < 20, "%.1f s" % (time.monotonic() - start))
    b.is_true(b.activations() == 2, "the bearer of before, which can be dead")
    registered(b, s)


@scenario
def wlan_network_ends_bearer(b):
    """The network moves the PDN: its bearer on LTE goes by itself, before the tunnel is reported, or after. No new one."""
    s, t = begin(b, -60)
    t.wants("yes")
    t.says(state="connecting")
    pause(0.3)
    b.slots[1].gone("ims")
    pause(3)
    b.is_true(b.activations() == 1 and len(s.all("session")) == 1, "a bearer while the tunnel comes")
    t.up(address6=s.now["address"])
    b.is_true(s.session(count=2)["access"] == "wlan", "session")
    registered(b, s)
    pause(8)
    b.is_true(b.activations() == 1, "a bearer again")
    wlan(b, None)
    s.session(count=3)
    t.down("tunnel-lost", 1)    # the network has moved it back
    registered(b, s)
    t.wants("no")
    wlan(b, -60)
    t.wants("yes", 15)
    b.is_true("address6" not in t.now, "connect: %s" % t.now)
    t.up(address6=s.now["address"])
    s.session(count=4)
    b.slots[1].gone("ims")
    registered(b, s)
    pause(3)
    b.is_true(b.activations() == 2 and len(s.all("session")) == 4, "a bearer again")


@scenario
def wlan_tunnel_ends_on_the_way_back(b):
    """The bearer on LTE comes, and with it the network ends the tunnel. No other tunnel then."""
    s, t = on_wlan(b)
    b.slots[1].hold = {"+EAPNACT=1"}
    pause(8.5)
    wlan(b, None)
    b.wait(lambda: b.activations() == 2, "a bearer", 6)
    t.down("tunnel-lost", 1)
    t.wants("no")
    b.slots[1].release()
    m = s.session(count=3)
    b.is_true(m["access"] == "lte-fdd", "session: %s" % m)
    registered(b, s)
    shows(b, "no", "no-network")


# ---- a WLAN that comes and goes

@scenario
def wlan_brake(b):
    """The first loss costs nothing, then it takes longer, also after a restart of ModemManager; without LTE only a little."""
    s, t = on_wlan(b)
    pause(8)
    wlan(b, None)
    s.session(count=3)
    t.wants("no")
    t.down()
    registered(b, s)
    wlan(b, -60)
    t.wants("yes", 12)
    wlan(b, None)               # without a tunnel yet
    t.wants("no")
    b.is_true("has to be steady" not in b.journal(), "log")
    pause(3)
    wlan(b, -60)
    pause(12)
    t.wants("no")
    b.is_true("WLAN was lost 2 times, it has to be steady for 30 s" in b.journal(), "log")
    b.procs[1].kill()
    b.procs[1].wait()
    b.procs.pop()
    b.wait(lambda: not s.open and not t.open, "channels closed")
    b.start_manager()
    t = Tunnel(b)
    b.services.append(t)
    s = b.serve()
    s.session()
    registered(b, s)
    pause(12)
    t.wants("no")
    b.slots[1].register(0, 0)   # nothing but WLAN any more
    t.wants("yes", 6)
    b.before = {}


@scenario
def wlan_too_many_tunnels(b):
    """Whatever the reason is: at some time it is enough."""
    s, t = begin(b, -60)
    t.wants("yes")
    for i in range(12):
        t.says(state="connecting")
        t.down("error", 30)
        pause(0.1)
    t.wants("no")
    b.is_true("too many tunnels within an hour" in b.journal(), "log")
    shows(b, "no")
    b.shows("yes", "none")


class Flapping:
    """imsd and imsd-epdg as they are, a WLAN that is there for a minute and away for a minute. Counts."""

    def __init__(self, b, volte, minutes):
        self.b, self.tunnels, self.away, self.longest, self.off = b, 0, 0, 0, None
        router = b.wires.router
        b.wires.router = lambda n: router(n, lifetime=7200)     # it advertises only once
        self.s, self.t = begin(b, None, volte=volte)
        self.state, self.there = "down", False
        self.t.now = self.t.all("connect")[-1]
        self.s.on, self.t.on = self.session, self.connect
        if not volte:
            radio(b, False)
        start = last = time.monotonic()
        while time.monotonic() - start < 60 * minutes:
            there = int((time.monotonic() - start) / 60) % 2 == 0
            if there != self.there:
                self.there = there
                wlan(b, -60 if there else None)
                self.carrier()
            pause(0.2)
            p, now = b.ims(), time.monotonic()
            if "yes" in (p["VolteRegistration"], p["VowifiRegistration"]):
                self.off = None
            else:
                self.off = self.off or last
                self.away += now - last
                self.longest = max(self.longest, now - self.off)
            last = now
        self.s.on = self.t.on = lambda m: None

    def later(self, seconds, f):
        def run():
            if self.t.open:
                f()
            return False
        GLib.timeout_add(int(seconds * 1000), run)

    def session(self, m):
        if m["type"] == "session":
            self.s.now = m
            self.later(1, lambda: self.s.now is m and self.s.status("yes", until=int(time.clock_gettime(time.CLOCK_BOOTTIME) * 1000) + 7200000))
        elif m["type"] == "stop":
            self.s.now = {"generation": 0}
            self.s.send("stopped", m["generation"])

    def connect(self, m):
        if m["type"] == "connect":
            self.t.now = m
            self.carrier()

    def carrier(self):
        """What the tunnel service does with its wish and the WLAN"""
        if self.t.now["want"] != "yes":
            if self.state != "down":
                self.state = "down"
                self.t.down()
        elif self.there and self.state == "down":
            self.state = "connecting"
            self.tunnels += 1
            self.t.says(state="connecting")
            self.later(1.2, self.up)
        elif self.there and self.state == "suspended":
            self.state = "up"
            self.t.up()
        elif not self.there and self.state == "up":
            self.state = "suspended"
            self.t.says(state="suspended")
            self.later(30, self.over)
        elif not self.there and self.state == "connecting":
            self.over()

    def up(self):
        if self.state == "connecting" and self.there:
            self.state = "up"
            self.t.up()

    def over(self):
        if not self.there and self.state in ("suspended", "connecting"):
            self.state = "down"
            self.t.down("no-network")


def flapping(b, volte):
    f = Flapping(b, volte, float(os.environ.get("MINUTES", 30)))
    b.result = "%d tunnels, %.0f s without a registration, the longest time %.0f s" % (f.tunnels, f.away, f.longest)
    b.is_true(f.tunnels <= (12 if volte else 30), b.result)


@setup(long=True)
@scenario
def wlan_flapping(b):
    flapping(b, True)


@setup(long=True)
@scenario
def wlan_flapping_alone(b):
    """The radio is off: only the WLAN"""
    flapping(b, False)


@scenario
def wlan_lte_fails(b):
    """WLAN gets poor, but there is no bearer on LTE: the registration stays. The second time it ends: calls go circuit switched."""
    s, t = on_wlan(b)
    b.slots[1].reject["ims"] = 5868
    pause(8.5)
    wlan(b, -88)
    b.wait(lambda: b.activations() == 2, "an attempt on LTE", 6)
    b.wait(lambda: b.slots[1].in_front(), "WLAN in front again", 5)
    b.is_true(len(s.all("session")) == 2 and len(s.all("stop")) == 1 and t.now["want"] == "yes", "ended: %s" % s.got[-2:])
    shows(b, "yes")
    b.wait(lambda: len(s.all("stop")) == 2, "end", 20)
    b.is_true((s.all("stop")[-1]["network"], s.all("stop")[-1]["reason"]) == ("yes", "disabled"), "stop: %s" % s.all("stop"))
    s.send("stopped", s.now["generation"])
    t.wants("no")


@setup(operator="26201")
@scenario
def wlan_prefers_ims(b):
    """A provider for whom LTE comes first: WLAN when LTE is poor, or has no IMS."""
    s, t = begin(b, -50)
    pause(4)
    b.is_true(all(m["want"] == "no" for m in t.all("connect")), "tunnel wanted")
    b.slots[1].rsrp = -118
    t.wants("yes")
    t.up()
    s.session(count=2)
    registered(b, s)
    b.slots[1].rsrp = -108
    pause(11)
    b.is_true(len(s.all("session")) == 2, "back too early")
    b.slots[1].rsrp = -100
    s.session(count=3)
    t.wants("no")
    registered(b, s)
    b.slots[1].register(1, 0)       # 2G
    t.wants("yes", 15)


# ---- the card

@scenario
def wlan_one_card(b):
    """The registration and the tunnel ask at the same time: one after the other, both get their answer."""
    s, t = begin(b, -60)
    t.wants("yes")
    other = RAND[2:] + "00"
    b.cards[1].answers = [(1, b.cards[1].usual)]
    s.ask(1)
    b.wait(lambda: len(b.cards[1].asked) == 1, "card")
    t.ask(2, rand=other)
    pause(0.5)
    b.is_true(len(b.cards[1].asked) == 1 and not t.all("aka-result"), "both at once")
    b.is_true(s.answer(1)["result"] == "ok" and t.answer(2)["result"] == "ok", "answers")
    b.is_true([other.upper() in a[1].upper() for a in b.cards[1].asked] == [False, True], "asked: %s" % b.cards[1].asked)
    # and the other way round, with a second one of the same side
    b.cards[1].answers = [(1, b.cards[1].usual)]
    t.ask(3)
    t.ask(4)
    s.ask(5)
    b.is_true(t.answer(4)["result"] == "busy" and t.answer(3)["result"] == "ok" and s.answer(5)["result"] == "ok", "answers")


# ---- the wish

@scenario
def wlan_wish_off(b):
    """Deregistered over the tunnel, the modem as before, then LTE. The client's call ends when the modem is told."""
    s, t = on_wlan(b)
    b.modem.commands.clear()
    r = desire(b, False, wait=False)
    b.wait(lambda: len(s.all("stop")) == 2, "stop")
    stop = s.all("stop")[-1]
    b.is_true((stop["reason"], stop["network"], stop["limit"]) == ("disabled", "yes", "3000"), "stop: %s" % stop)
    pause(0.5)
    b.is_true(t.open and t.now["want"] == "yes", "the tunnel goes before the end")
    s.send("stopped", stop["generation"])
    b.done(r)
    b.wait(lambda: not t.open, "end of the tunnel channel")
    b.is_true(t.all("connect")[-1]["want"] == "no", "connect: %s" % t.all("connect"))
    s.session(count=3)
    b.wait(lambda: about_wlan(b)[:4] == OFF, "commands: %s" % about_wlan(b))
    registered(b, s)
    shows(b, "no")
    b.is_true(sorted(os.listdir(b.channel)) == ["sim1"], "channel: %s" % os.listdir(b.channel))


@scenario
def wlan_only(b):
    """Without voice over LTE: no bearer for IMS, ever."""
    s, t = on_wlan(b, volte=False)
    b.is_true(not b.activations(), "a bearer")
    b.is_true([c for c in b.sent(1, r"AT\+ECFG")], "operator for IMS not looked at")
    pause(8.5)
    wlan(b, -90)
    b.wait(lambda: s.all("stop"), "stop")
    b.is_true(s.all("stop")[0]["network"] == "yes", "stop: %s" % s.all("stop"))
    s.send("stopped", s.now["generation"])
    t.wants("no")
    shows(b, "no")
    b.is_true(not b.activations(), "a bearer")


@scenario
def wlan_not_wanted(b):
    """Offered, but without the wish: the modem gets no other command, and there is no channel."""
    wlan(b, -50)
    s, m = b.running()
    b.is_true(b.ims()["VowifiOffered"] and b.ims()["VowifiDesired"] == "no", "%s" % b.ims())
    pause(3)
    b.is_true(not b.sent(1, r"AT\+(EWIFI|EWFCP|EIMSCFG=1,0,1|CESQ)") and os.listdir(b.channel) == ["sim1"], "commands: %s" % b.modem.commands)
    b.is_true(b.ims()["CallAccess"] == "none", "%s" % b.ims())


@scenario
def wlan_both_sims(b):
    b.internet()
    s1, t1 = on_wlan(b, slot=1)
    s2, t2 = on_wlan(b, slot=2)
    b.is_true(s1.now["dev"] == "ims-wlan1" and s2.now["dev"] == "ims-wlan2", "devices")
    t1.down("tunnel-lost", 1)
    s1.session(count=3)
    pause(1)
    b.is_true(len(s2.all("session")) == 2 and s2.open, "SIM 2 has lost it as well")


# ---- the radio

@scenario
def wlan_radio_off(b):
    """Over WLAN before: nothing changes. The wish still counts, and so does the level."""
    s, t = on_wlan(b)
    n = len(s.got)
    radio(b, False)
    pause(1)
    b.is_true(len(s.got) == n and s.open and t.open and b.slots[1].in_front(), "disturbed: %s" % s.got[n:])
    shows(b, "yes", supported="yes")
    s.ask(9)
    b.is_true(s.answer(9)["result"] == "ok", "card")
    s.status("no", reason="timeout")
    shows(b, "no", "timeout")
    s.status("yes", "yes", until=int(time.clock_gettime(time.CLOCK_BOOTTIME) * 1000) + 600000)
    shows(b, "yes")
    wlan(b, -92)
    pause(13)
    b.is_true(len(s.all("session")) == 2, "poor, but there is nothing else")
    radio(b, True)
    s.session(20, count=3)
    t.wants("no")
    b.shows("pending", "none")
    # off, on and off again without the radio
    wlan(b, -50)
    radio(b, False, wait=False)
    b.wait(lambda: s.all("stop")[-1]["reason"] == "flight-mode", "stop")
    s.send("stopped", s.now["generation"])
    t.wants("yes")
    t.up()
    b.is_true(s.session(count=4)["access"] == "wlan", "session")
    r = desire(b, False, wait=False)
    b.wait(lambda: s.all("stop")[-1]["reason"] == "disabled", "stop")
    s.send("stopped", s.now["generation"])
    b.done(r)
    b.wait(lambda: not s.open and not t.open and not os.listdir(b.channel), "end of the channels")
    b.is_true(b.slots[1].wlan["EWFCP"] == b.slots[1].wlan["EIMSCFG"] == 0, "modem: %s" % b.slots[1].wlan)
    desire(b, True)
    b.wait(lambda: os.path.exists(b.channel + "/wlan1"), "channel")


@scenario
def wlan_radio_off_calls(b):
    """Calls over WLAN without the radio, out and in, also those the modem has a part in; an ordinary one fails."""
    s, t = on_wlan(b, kind=over_ims.Caller)
    radio(b, False)
    b.is_true(not b.prop(b.path, MM + ".Modem.Voice", "EmergencyOnly"), "emergency calls only")
    b.modem.commands.clear()
    r = b.dial(over_ims.A)
    n = s.dialled()
    s.word(n, "leg")
    b.wait(lambda: over_ims.dialled(b) == [over_ims.A], "ATD")
    s.word(n, "dialing")
    b.done(r)
    s.word(n, "active")
    b.expect(call1="active")
    b.wait(lambda: b.ims()["CallAccess"] == "wlan", "access of the call")
    s.ended(n, "remote-hangup")
    b.expect()
    b.modem.calls.clear()
    n = s.ring()
    b.expect(call2="ringing-in")
    r = b.call("call2", "Accept")
    s.told("accept", n)
    s.word(n, "active")
    b.done(r)
    b.expect(call2="active")
    s.ended(n, "remote-hangup")
    b.expect()
    s.status("no", reason="timeout")
    b.wait(lambda: b.prop(b.path, MM + ".Modem.Voice", "EmergencyOnly"), "emergency calls only")


@scenario
def wlan_radio_off_from_lte(b):
    """Over LTE before, without a WLAN: that ends as ever. Then a WLAN comes."""
    s, t = begin(b)
    radio(b, False, wait=False)
    b.wait(lambda: s.all("stop"), "stop")
    b.is_true((s.all("stop")[0]["reason"], s.all("stop")[0]["network"]) == ("flight-mode", "yes"), "stop: %s" % s.all("stop"))
    s.send("stopped", s.now["generation"])
    b.wait(lambda: not b.ims_pdn(), "end of the PDN")
    pause(1)
    wlan(b, -80)
    t.wants("yes")
    t.up()
    m = s.session(count=2)
    b.is_true(m["access"] == "wlan", "session: %s" % m)
    s.status("yes", "yes", until=int(time.clock_gettime(time.CLOCK_BOOTTIME) * 1000) + 600000)
    shows(b, "yes")


# ---- restarts

@scenario
def wlan_services_restart(b):
    """imsd comes back: the same session. The tunnel service comes back: LTE meanwhile."""
    s, t = on_wlan(b)
    m = s.now
    s.close()
    shows(b, "unknown", "unknown", voice="unknown")
    s = b.serve()
    b.is_true(s.session()["generation"] == m["generation"] and s.now["access"] == "wlan", "session: %s" % s.now)
    registered(b, s)
    t.close()
    s.session(count=2)
    b.is_true(s.now["access"] == "lte-fdd", "session: %s" % s.now)
    registered(b, s)
    shows(b, "unknown", "unknown", voice="unknown")
    t = Tunnel(b)
    b.services.append(t)
    t.wants("yes")
    t.up()
    b.is_true(s.session(count=3).get("access") == "wlan", "session")


@scenario
def wlan_manager_killed(b):
    """The new one takes the tunnel over that is still there."""
    s, t = on_wlan(b)
    b.procs[1].kill()
    b.procs[1].wait()
    b.procs.pop()
    b.wait(lambda: not s.open and not t.open, "channels closed")
    b.start_manager()
    t = Tunnel(b)
    b.services.append(t)
    s = b.serve()
    t.wants("yes", 10)
    t.up()
    b.wait(lambda: "wlan" in sessions(s), "session over WLAN", 20)
    s.session()
    registered(b, s)
    b.before = {}


@scenario
def wlan_manager_ends(b):
    """In good order: deregistered."""
    s, t = on_wlan(b)
    b.procs[1].terminate()
    b.wait_end(s)
    b.is_true([(x["reason"], x["network"]) for x in s.all("stop")[1:]] == [("flight-mode", "yes")], "stop: %s" % s.all("stop"))
    b.is_true(t.all("connect")[-1]["want"] == "no", "connect: %s" % t.all("connect"))


@scenario
def wlan_card_gone(b):
    s, t = on_wlan(b)
    b.slots[1].urc("+ESIMS: 0,11")
    b.wait(lambda: len(s.all("stop")) == 2, "stop")
    b.is_true((s.all("stop")[-1]["reason"], s.all("stop")[-1]["network"]) == ("sim-change", "no"), "stop: %s" % s.all("stop"))
    b.wait(lambda: not t.open, "end of the tunnel channel")


# ---- LTE

@setup(tunnel_installed=False)
@scenario
def lte_bearer_lost_soon_back(b):
    """The network takes the bearer away: back in seconds, the second time in a row only after a while."""
    s, m = b.running()
    b.slots[1].gone("ims")
    start = time.monotonic()
    s.session(count=2)
    b.is_true(time.monotonic() - start < 6, "%.1f s" % (time.monotonic() - start))
    b.slots[1].gone("ims")
    pause(8)
    b.is_true(len(s.all("session")) == 2, "again at once")


# ---- calls

@scenario
def wlan_calls_stay(b):
    """No move during a call, and the tunnel is not begun: some networks end the bearer on LTE when it comes."""
    s, t = begin(b, kind=over_ims.Caller)
    b.use(1)
    b.modem.commands.clear()
    b.dial(over_ims.A)
    n = s.dialled()
    s.word(n, "dialing")
    s.word(n, "active")
    b.expect(call1="active")
    b.wait(lambda: b.ims()["CallAccess"] == "lte", "access of the call")
    wlan(b, -50)
    pause(5)
    b.is_true(all(m["want"] == "no" for m in t.all("connect")), "tunnel wanted")
    s.ended(n, "remote-hangup")
    b.expect()
    b.wait(lambda: b.ims()["CallAccess"] == "none", "access of the call")
    t.wants("yes")
    b.dial(over_ims.A)          # while the tunnel is being made
    n = s.dialled(2)
    s.word(n, "dialing")
    t.wants("no")
    s.ended(n, "remote-hangup")
    t.wants("yes")
    t.up()
    s.session(count=2)
    registered(b, s)
    b.dial(over_ims.A)
    n = s.dialled(3)
    s.word(n, "dialing")
    s.word(n, "active")
    b.wait(lambda: b.ims()["CallAccess"] == "wlan", "access of the call")
    wlan(b, -95)
    pause(12)
    b.is_true(len(s.all("session")) == 2 and s.open, "moved in a call")
    b.is_true(not over_ims.dialled(b), "dialled at the modem: %s" % over_ims.dialled(b))
    s.ended(n, "remote-hangup")
    s.session(count=3)


@scenario
def wlan_call_loses_tunnel(b):
    """The call goes with the tunnel, and LTE comes at once."""
    s, t = on_wlan(b, kind=over_ims.Caller)
    b.dial(over_ims.A)
    n = s.dialled()
    s.word(n, "dialing")
    s.word(n, "active")
    b.expect(call1="active")
    t.says(state="suspended")
    pause(3)
    b.expect(call1="active")
    t.down("no-network")
    b.expect()
    s.session(count=3)


def emergency(b, seconds=0.5):
    """ATD goes out at once, circuit switched, and nothing about WLAN goes before it."""
    b.modem.commands.clear()
    start = time.monotonic()
    b.dial("115")
    b.wait(lambda: over_ims.dialled(b), "ATD", 3)
    took = time.monotonic() - start
    b.is_true(over_ims.dialled(b) == ["115"] and took < seconds, "%s after %.2f s" % (over_ims.dialled(b), took))
    b.is_true(not about_wlan(b) and not b.sent(1, r"AT\+E(APNACT|PDN)"), "commands: %s" % b.modem.commands)
    b.wait(lambda: b.ims()["CallAccess"] == "cs", "access of the call")


@scenario
def wlan_emergency(b):
    s, t = on_wlan(b, kind=over_ims.Caller)
    emergency(b)
    b.is_true(not s.all("dial"), "with the service: %s" % s.all("dial"))
    wlan(b, -95)
    pause(4)
    b.is_true(len(s.all("session")) == 2 and not about_wlan(b), "moved during it")


@scenario
def wlan_emergency_ends_call(b):
    s, t = on_wlan(b, kind=over_ims.Caller)
    b.dial(over_ims.A)
    n = s.dialled()
    s.word(n, "dialing")
    s.word(n, "active")
    b.expect(call1="active")
    emergency(b)
    s.told("hangup", n)


@scenario
def wlan_emergency_in_a_move(b):
    """While the modem is slow with a command about WLAN, and in the middle of the way."""
    s, t = begin(b, -60, kind=over_ims.Caller)
    b.use(1)
    t.wants("yes")
    b.modem.hold.add('+EWIFIASC="wlan0",1')
    t.up()
    b.wait(lambda: b.sent(1, r'AT\+EWIFIASC="wlan0",1'), "the modem being told", 6)
    emergency(b)
    b.modem.hold.clear()
    pause(6)
    b.is_true(len(s.all("session")) == 1, "a registration during it: %s" % sessions(s))


@scenario
def wlan_emergency_while_leaving(b):
    """On the way back, with the bearer for IMS being set up."""
    s, t = on_wlan(b, kind=over_ims.Caller)
    pause(8.5)
    b.modem.hold.add("+EAPNACT")
    wlan(b, -95)
    b.wait(lambda: b.sent(1, r'AT\+EAPNACT=1,"ims"'), "the bearer", 6)
    b.modem.hold.clear()
    emergency(b, 3)
