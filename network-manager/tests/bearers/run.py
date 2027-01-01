#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests for the bearer of NetworkManager next to a bearer of another client, as the data context of an IMS service.

usage: run.py <directory printed by build.sh> <build directory of ../../../modemmanager/tests/calls/build.sh>
              [-v] [-j N] [--keep DIR] [scenario...]

The real NetworkManager and ModemManager with the simulated modem of ../../../modemmanager/tests/bearers/run.py. Each scenario
has a private D-Bus daemon and a user, mount and network namespace of its own (unshare, no root needed) with an empty /run
and dummy ccmni links: nothing reaches the network, the system bus or the NetworkManager of this computer.
"""

import argparse
import concurrent.futures
import importlib.util
import os
import re
import shutil
import subprocess
import sys
import uuid

from gi.repository import Gio, GLib

sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location("bearers", os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "../../../modemmanager/tests/bearers/run.py"))
bearers = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bearers)
Failed, pause, INTERNET, IMS = bearers.Failed, bearers.pause, bearers.INTERNET, bearers.IMS
OTHER = "other.invalid"
NM, ROOT = "org.freedesktop.NetworkManager", "/org/freedesktop/NetworkManager"
OFF, ON = 30, 100       # NMDeviceState: disconnected, activated
AGENT = """<node><interface name="org.freedesktop.NetworkManager.SecretAgent">
<method name="GetSecrets"><arg type="a{sa{sv}}" direction="in"/><arg type="o" direction="in"/><arg type="s" direction="in"/>
<arg type="as" direction="in"/><arg type="u" direction="in"/><arg type="a{sa{sv}}" direction="out"/></method>
<method name="CancelGetSecrets"><arg type="o" direction="in"/><arg type="s" direction="in"/></method>
<method name="SaveSecrets"><arg type="a{sa{sv}}" direction="in"/><arg type="o" direction="in"/></method>
<method name="DeleteSecrets"><arg type="a{sa{sv}}" direction="in"/><arg type="o" direction="in"/></method></interface></node>"""
CONFIG = """[main]
plugins=keyfile
auth-polkit=false
dns=none
rc-manager=unmanaged
hostname-mode=none
no-auto-default=*
[device-modem]
match-device=type:gsm
keep-connected-on-sleep=%s
"""


class Bench(bearers.Bench):
    nm = keep_connected = None

    def begin(self):
        super().begin()
        self.device_states = []
        self.bus.signal_subscribe(NM, NM + ".Device", "StateChanged", None, None, 0, self.device_changed)
        self.nmlog = open(os.path.join(self.dir, "NetworkManager.log"), "w")
        self.start_nm()

    def start_nm(self):
        config = os.path.join(self.dir, "NetworkManager.conf")
        with open(config, "w") as f:
            f.write(CONFIG % ("yes" if self.keep_connected else "no"))
        self.network_manager = subprocess.Popen(
            [self.nm + "/sbin/NetworkManager", "--debug", "--log-level=DEBUG", "--config=" + config,
             "--config-dir=" + self.dir + "/none"],
            env={**os.environ, "DBUS_SYSTEM_BUS_ADDRESS": self.address}, stdout=self.nmlog, stderr=self.nmlog)
        self.wait(self.find_device, "modem as a device of NetworkManager", 20)
        self.wait(lambda: self.device_state() == OFF, "device ready")
        pause(0.1)
        self.device_states.clear()

    def find_device(self):
        self.device = next((d for d in self.dbus(ROOT, NM, "GetDevices", name=NM)[0] if self.of(d, ".Device", "DeviceType") == 8), None)
        return self.device

    def of(self, path, iface, name):
        return self.dbus(path, "org.freedesktop.DBus.Properties", "Get", GLib.Variant("(ss)", (NM + iface, name)), NM)[0]

    def set(self, path, iface, name, value):
        self.dbus(path, "org.freedesktop.DBus.Properties", "Set", GLib.Variant("(ssv)", (NM + iface, name, value)), NM)

    def device_state(self):
        return self.of(self.device, ".Device", "State")

    def device_changed(self, _c, _s, _path, _i, _signal, args):
        new, _old, reason = args.unpack()
        self.device_states.append(new)
        self.log("     ** device state %d (reason %d)" % (new, reason))

    def profile(self, apn=INTERNET, auto=False, pin=None):
        """Without an APN: the one of the provider."""
        s = GLib.Variant
        return self.dbus(ROOT + "/Settings", NM + ".Settings", "AddConnectionUnsaved", s("(a{sa{sv}})", ({
            "connection": {"id": s("s", apn or "provider"), "uuid": s("s", str(uuid.uuid4())), "type": s("s", "gsm"), "autoconnect": s("b", auto)},
            "gsm": {**({"apn": s("s", apn)} if apn else {"auto-config": s("b", True)}), **({"pin": s("s", pin)} if pin else {})}, "ipv4": {"method": s("s", "auto")}, "ipv6": {"method": s("s", "disabled")}},)), NM)[0]

    def on(self, profile):
        """Internet on; does not wait for it."""
        return self.dbus(ROOT, NM, "ActivateConnection", GLib.Variant("(ooo)", (profile, self.device, "/")), NM)[0]

    def agent(self):
        """A secret agent as the one of the desktop, that has no PIN. Returns the list of what it is asked for."""
        asked = []

        def call(_bus, _sender, _path, _interface, method, args, invocation):
            if method == "GetSecrets":
                asked.append((args.unpack()[2], args.unpack()[3]))
                invocation.return_dbus_error(NM + ".SecretAgent.NoSecrets", "none")
            else:
                invocation.return_value(None)
        self.bus.register_object(ROOT + "/SecretAgent", Gio.DBusNodeInfo.new_for_xml(AGENT).interfaces[0], call, None, None)
        self.dbus(ROOT + "/AgentManager", NM + ".AgentManager", "Register", GLib.Variant("(s)", ("test.agent",)), NM)
        return asked

    def off(self):
        """Internet off, as the user interface does it."""
        self.dbus(self.device, NM + ".Device", "Disconnect", name=NM)

    def device_is(self, state, seconds=10):
        self.wait(lambda: self.device_state() == state, "device state %d" % state, seconds)

    def internet_and_ims(self, auto=False):
        profile = self.profile(auto=auto)
        if not auto:
            self.on(profile)
        self.device_is(ON)
        self.service()
        self.up(IMS, INTERNET)
        self.modem.commands.clear()
        self.modem_states.clear()
        self.device_states.clear()
        return profile

    def close(self):
        if hasattr(self, "network_manager"):
            self.network_manager.kill()
            self.network_manager.wait()
            self.nmlog.close()
            if self.keep:
                os.makedirs(self.keep, exist_ok=True)
                shutil.copy(self.nmlog.name, os.path.join(self.keep, self.name + ".nm"))
        super().close()


def internet_off(b):
    b.internet_and_ims()
    b.off()
    b.device_is(OFF)
    b.up(IMS)
    b.released(1)
    b.unseen()


def internet_off_and_on(b):
    profile = b.internet_and_ims()
    for _ in range(2):
        b.off()
        b.device_is(OFF)
        b.up(IMS)
        b.on(profile)
        b.device_is(ON)
        b.up(IMS, INTERNET)
    b.unseen()


def internet_deactivated(b):
    """By its active connection instead of the device."""
    active = b.on(b.profile())
    b.device_is(ON)
    b.service()
    b.dbus(ROOT, NM, "DeactivateConnection", GLib.Variant("(o)", (active,)), NM)
    b.device_is(OFF)
    b.up(IMS)


def internet_other_profile(b):
    b.internet_and_ims()
    b.on(b.profile(OTHER))
    b.wait(lambda: b.connected() == [IMS, OTHER], "the other APN")
    b.device_is(ON)
    b.up(IMS, OTHER)
    b.released(1)


def internet_off_while_connecting(b):
    """No bearer is known to NetworkManager yet, the modem answers late."""
    b.service()
    b.modem.hold.add('+EAPNACT=1,"%s"' % INTERNET)
    b.on(b.profile())
    b.wait(lambda: b.modem.held, "activation")
    b.off()
    pause(0.3)
    b.modem.release()
    b.device_is(OFF)
    b.up(IMS)


def internet_off_and_on_while_connecting(b):
    profile = b.profile()
    b.service()
    b.modem.hold.add('+EAPNACT=1,"%s"' % INTERNET)
    b.on(profile)
    b.wait(lambda: b.modem.held, "activation")
    b.off()
    pause(0.3)
    b.modem.release()
    b.device_is(OFF)
    b.on(profile)
    b.device_is(ON)
    b.up(IMS, INTERNET)


def internet_off_while_not_permitted(b):
    """The bearer waits up to 30 s for the permission of the modem: named, it is given up at once."""
    b.service()
    b.modem.permitted = False
    b.on(b.profile())
    b.wait(lambda: INTERNET in b.bearers(), "bearer")
    pause(0.5)
    b.off()
    b.device_is(OFF, 4)
    b.up(IMS)


def internet_managed_anew_while_connecting(b):
    """Nobody waits for the end of the first attempt. The next one does, or its bearer would be taken away."""
    profile = b.profile()
    b.service()
    b.modem.hold.add('+EAPNACT=1,"%s"' % INTERNET)
    b.on(profile)
    b.wait(lambda: b.modem.held, "activation")
    b.set(b.device, ".Device", "Managed", GLib.Variant("b", False))
    b.device_is(10)
    b.set(b.device, ".Device", "Managed", GLib.Variant("b", True))
    b.device_is(OFF)
    b.on(profile)
    pause(0.5)
    b.modem.release()
    b.device_is(ON)
    b.up(IMS, INTERNET)
    if 120 in b.device_states:
        raise Failed("device states: %s" % b.device_states)


def late(b, apn, seconds):
    """The answer to the request takes longer than NetworkManager waits for it."""
    b.modem.hold.add('+EAPNACT=1,"%s"' % apn)
    b.on(b.profile(apn))
    b.wait(lambda: b.modem.held, "activation")
    b.wait(lambda: 120 in b.device_states, "given up", seconds)
    b.device_is(OFF)
    b.modem.release()


def internet_answer_too_late(b):
    b.service()
    late(b, INTERNET, 15)
    b.up(IMS)


def off_before_the_bearer(b):
    """The request waits for the registration, there is no bearer to name yet."""
    b.modem.register(False)
    b.on(b.profile())
    pause(1)
    if INTERNET in b.bearers() or b.device_state() == OFF:
        raise Failed("the request does not wait")
    b.off()


def internet_off_before_the_bearer(b):
    b.service()
    off_before_the_bearer(b)
    pause(0.5)
    b.modem.register(True)
    b.device_is(OFF)
    b.up(IMS)
    b.on(b.profile())
    b.device_is(ON)
    b.up(IMS, INTERNET)


def internet_apn_of_the_provider(b):
    """Does not wait for the end of the other bearer: here there is no operator to look up, so it fails at once."""
    b.service()
    b.on(b.profile(None))
    b.wait(lambda: 120 in b.device_states, "attempt", 5)
    b.up(IMS)


def internet_fails(b):
    """Refused by the network: the attempt ends, the other bearer stays."""
    b.service()
    b.modem.barred = OTHER
    b.on(b.profile(OTHER))
    b.wait(lambda: 120 in b.device_states, "failed")
    b.device_is(OFF)
    b.up(IMS)


def network_takes_internet(b):
    """The state of the modem does not change with another bearer up. The connection must not stay up without a PDN."""
    b.internet_and_ims(auto=True)
    for _ in range(2):
        b.device_states.clear()
        b.modem.lost(INTERNET)
        b.wait(lambda: 120 in b.device_states, "loss noticed")
        b.device_is(ON)
        b.up(IMS, INTERNET)


def network_takes_ims(b):
    b.internet_and_ims()
    b.modem.lost(IMS)
    b.up(INTERNET)
    if b.device_states:
        raise Failed("device states: %s" % b.device_states)


def ims_ends_while_connecting(b):
    """Its end is not the end of the attempt."""
    ims = b.service()
    b.modem.hold.add('+EAPNACT=1,"%s"' % INTERNET)
    b.on(b.profile())
    b.wait(lambda: b.modem.held, "activation")
    b.modem.lost(IMS)
    pause(0.5)
    b.modem.release()
    b.device_is(ON)
    b.up(INTERNET)
    if 120 in b.device_states:
        raise Failed("device states: %s" % b.device_states)


def ims_alone(b):
    """The other client works without a connection of NetworkManager, which leaves it alone."""
    path = b.service()
    b.up(IMS)
    b.done(b.disconnect(path))
    b.up()
    if b.device_states:
        raise Failed("device states: %s" % b.device_states)


def airplane_mode(b):
    b.internet_and_ims(auto=True)
    b.set(ROOT, "", "WwanEnabled", GLib.Variant("b", False))
    b.wait(lambda: b.modem.cfun == 4, "radio off")
    b.up(state=bearers.DISABLED)
    b.set(ROOT, "", "WwanEnabled", GLib.Variant("b", True))
    b.wait(lambda: b.connected() == [INTERNET], "internet back", 20)
    b.device_is(ON)
    b.up(INTERNET)      # the other one is up to its owner


def radio(b, *requests):
    for on in requests:
        b.set(ROOT, "", "WwanEnabled", GLib.Variant("b", on))
        pause(0.1)


def radio_is(b, on):
    """And stays so."""
    def reached():
        return b.modem.cfun == (1 if on else 4) and \
            b.prop(b.path, bearers.MM + ".Modem", "State") == (bearers.REGISTERED if on else bearers.DISABLED)
    b.wait(reached, "radio %s" % ("on" if on else "off"), 15)
    pause(2)
    if not reached():
        raise Failed("radio does not stay %s" % ("on" if on else "off"))


def quickly(b, start, *requests):
    """The first request is held in the modem while the others come in, the last one counts. No autoconnect: a new
    connection would enable the modem anyway."""
    if not start:
        radio(b, False)
        radio_is(b, False)
    b.modem.hold.add("+CFUN=1" if requests[0] else "+CLIP=0")
    radio(b, requests[0])
    b.wait(lambda: b.modem.held, "change of the radio")
    radio(b, *requests[1:])
    b.modem.release()
    radio_is(b, requests[-1])


def airplane_mode_on_and_off(b):
    quickly(b, True, False, True)


def airplane_mode_on_off_and_on(b):
    quickly(b, True, False, True, False)


def airplane_mode_off_and_on(b):
    quickly(b, False, True, False)


def airplane_mode_off_on_and_off(b):
    quickly(b, False, True, False, True)


def sleep(b, on):
    b.dbus(ROOT, NM, "Sleep", GLib.Variant("(b)", (on,)), NM)


def sleep_with_disconnect(b):
    """The default of NetworkManager: its connection goes, the other bearer is none of its business."""
    b.internet_and_ims(auto=True)
    sleep(b, True)
    b.wait(lambda: b.connected() == [IMS], "internet off", 5)
    b.up(IMS)
    sleep(b, False)
    b.wait(lambda: b.connected() == [IMS, INTERNET], "internet back", 15)
    b.up(IMS, INTERNET)


def sleep_kept(b):
    b.internet_and_ims(auto=True)
    sleep(b, True)
    b.up(IMS, INTERNET)
    sleep(b, False)
    b.up(IMS, INTERNET)
    b.released(0)


def stop_of_networkmanager(b):
    b.internet_and_ims()
    b.network_manager.terminate()
    b.network_manager.wait(20)
    pause(0.5)
    if IMS not in b.connected():
        raise Failed("ModemManager has %s" % b.connected())
    b.start_nm()
    b.on(b.profile())
    b.device_is(ON)
    b.up(IMS, INTERNET)


def quit_while_connecting(b):
    b.modem.hold.add('+EAPNACT=1,"%s"' % INTERNET)
    b.on(b.profile())
    b.wait(lambda: b.modem.held, "activation")
    b.network_manager.terminate()
    pause(0.3)
    b.modem.release()
    b.wait(lambda: b.network_manager.poll() is not None, "end of NetworkManager")


def internet_stop_while_connecting(b):
    """The bearer whose name NetworkManager did not learn any more is taken over by the next one."""
    b.service()
    quit_while_connecting(b)
    if IMS not in b.connected():
        raise Failed("ModemManager has %s" % b.connected())
    b.start_nm()
    b.on(b.profile())
    b.device_is(ON)
    b.up(IMS, INTERNET)
    b.off()
    b.up(IMS)


# Without a second bearer nothing may change

def single_internet(b):
    profile = b.profile()
    for _ in range(2):
        b.on(profile)
        b.device_is(ON)
        b.up(INTERNET)
        b.off()
        b.device_is(OFF)
        b.up()
    b.released(2)


def single_off_while_connecting(b):
    b.modem.hold.add('+EAPNACT=1,"%s"' % INTERNET)
    b.on(b.profile())
    b.wait(lambda: b.modem.held, "activation")
    b.off()
    pause(0.3)
    b.modem.release()
    b.device_is(OFF)
    b.up()


def single_off_before_the_bearer(b):
    """Without another bearer the request is aborted at once."""
    off_before_the_bearer(b)
    b.device_is(OFF, 2)
    b.modem.register(True)
    pause(1)
    b.up()


def single_answer_too_late(b):
    late(b, INTERNET, 15)
    b.up()


def single_stop_while_connecting(b):
    """NetworkManager asks for the disconnect and exits at once, now and then before the message is out: what counts is the next start."""
    quit_while_connecting(b)
    b.start_nm()
    b.on(b.profile())
    b.device_is(ON)
    b.up(INTERNET)
    b.off()
    b.up()


def single_network_takes_internet(b):
    b.profile(auto=True)
    b.device_is(ON)
    b.device_states.clear()
    b.modem.lost(INTERNET)
    b.wait(lambda: 120 in b.device_states, "loss noticed")
    b.device_is(ON)
    b.up(INTERNET)
    if b.device_states.count(120) != 1:
        raise Failed("device states: %s" % b.device_states)


# A SIM that is locked with its PIN

def pin_not_known(b):
    """Another program unlocks the SIM: NetworkManager asks nobody, and connects as soon as it can."""
    asked = b.agent()
    profile = b.profile(auto=True)
    pause(3)
    if asked or b.modem.pin is None:
        raise Failed("asked for %s" % asked)
    try:
        b.on(profile)
        pause(1)
    except GLib.Error as e:
        b.log("     " + str(e))
    if asked:
        raise Failed("asked for %s when it was activated" % asked)
    sim = b.prop(b.path, bearers.MM + ".Modem", "Sim")
    b.done(b.request(sim, bearers.MM + ".Sim", "SendPin", GLib.Variant("(s)", (PIN,))), 30)
    b.wait(lambda: b.connected() == [INTERNET], "internet after the SIM was unlocked", 60)
    b.device_is(ON)
    if asked:
        raise Failed("asked for %s after the SIM was unlocked" % asked)


def pin_in_the_profile(b):
    """As without the patch: NetworkManager unlocks the SIM."""
    asked = b.agent()
    b.profile(auto=True, pin=PIN)
    b.wait(lambda: b.connected() == [INTERNET], "internet", 60)
    if asked:
        raise Failed("asked for %s" % asked)


PIN = "1234"
SCENARIOS = "(internet|network|ims|airplane|sleep|stop|single|pin)_"


def inside(nm, mm, name, verbose, keep):
    """In the namespaces."""
    for d in ("/run", nm + "/etc", nm + "/var"):
        os.makedirs(d, exist_ok=True)
        subprocess.run(["mount", "-t", "tmpfs", "tmpfs", d], check=True)
    os.makedirs("/run/NetworkManager")
    os.makedirs(nm + "/var/lib/NetworkManager")
    for i in range(4):
        subprocess.run(["ip", "link", "add", "ccmni%d" % i, "type", "dummy"], check=True)
    b, error = Bench(mm, name, verbose, keep), None
    b.nm, b.keep_connected = nm, name == "sleep_kept"
    b.modem.pin = PIN if name.startswith("pin_") else None
    try:
        b.begin()
        globals()[name](b)
        if b.network_manager.poll():
            raise Failed("NetworkManager ended (%s)" % b.network_manager.returncode)
    except (Failed, GLib.Error) as e:
        error = str(e)
    finally:
        b.close()
    print("FAILED %s: %s" % (name, error) if error else "ok     " + name)
    return 1 if error else 0


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("nm")
    p.add_argument("mm")
    p.add_argument("-v", action="store_true", help="show the AT traffic")
    p.add_argument("-j", type=int, default=6, help="scenarios at the same time (default 6)")
    p.add_argument("--keep", help="write AT traffic (.at) and logs (.mm, .nm) of every scenario to this directory")
    p.add_argument("--inside", action="store_true", help=argparse.SUPPRESS)
    p.add_argument("scenario", nargs="*")
    a = p.parse_args()
    nm, mm = os.path.abspath(a.nm), os.path.abspath(a.mm)
    if a.inside:
        return inside(nm, mm, a.scenario[0], a.v, a.keep)
    for d in ("etc", "var"):
        os.makedirs(os.path.join(nm, d), exist_ok=True)

    def start(name):
        return subprocess.run(["unshare", "--user", "--map-root-user", "--net", "--mount", "--mount-proc", "--pid", "--fork", "--kill-child",
                               sys.executable, os.path.abspath(__file__), nm, mm, "--inside", name] + ["-v"] * a.v +
                              (["--keep", os.path.abspath(a.keep)] if a.keep else []),
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=120)
    names = a.scenario or [n for n in globals() if re.match(SCENARIOS, n)]
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(a.j) as pool:
        for r in pool.map(start, names):
            failed += r.returncode != 0
            print(r.stdout, end="", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
