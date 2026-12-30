#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Does an application get the position of the GPS receiver when the system clock is wrong, and again after the service of the receiver
closed the connection? A GeoClue made by build.sh runs on a bus of its own with a clock of its own (libfaketime), a position from the
network (the static source, which takes the system time as well) and a made up receiver with the right time.
usage: run.py <directory of build.sh> [start of a case ...]. Needs python3-dbus, python3-gi, dbus-daemon and libfaketime."""
import functools, glob, operator, os, pathlib, socket, subprocess, sys, tempfile, threading, time

import dbus

NAME, NETWORK, HERE = 'org.freedesktop.GeoClue2', (10.0, 20.0), (10.01, 20.01)
BUS = '''<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN" "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig><type>system</type><listen>unix:path=%s</listen><auth>EXTERNAL</auth><policy context="default"><allow user="*"/><allow own="*"/>
<allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/></policy></busconfig>'''
CONFIG = '''[network-nmea]
enable=true
nmea-socket=%s
[3g]
enable=false
[cdma]
enable=false
[modem-gps]
enable=false
[wifi]
enable=false
[static-source]
enable=true
[agent]
whitelist=clock-test
[clock-test]
allowed=true
system=true
users=
'''


def sentence(kind, at, place):
    """at: seconds since 1970 by the clock of the satellites"""
    lat, lon = ('%0*d%07.4f' % (w, int(x), (x - int(x)) * 60) for w, x in zip((2, 3), place))
    when = time.strftime('%H%M%S.00', time.gmtime(at))
    body = {'GGA': 'GPGGA,%s,%s,N,%s,E,1,08,1.5,5.0,M,40.0,M,,' % (when, lat, lon),
            'RMC': 'GPRMC,%s,A,%s,N,%s,E,1.0,90.0,010126,,,A' % (when, lat, lon)}[kind]
    return ('$%s*%02X\r\n' % (body, functools.reduce(operator.xor, body.encode()))).encode()


def agent(address):
    """The agent of the session, allows everything. GeoClue waits for one. A process of its own."""
    import dbus.mainloop.glib, dbus.service
    from gi.repository import GLib
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    path, name = '/org/freedesktop/GeoClue2/Agent', NAME + '.Agent'

    class Agent(dbus.service.Object):
        @dbus.service.method(name, in_signature='su', out_signature='bu')
        def AuthorizeApp(self, _, level):
            return True, level

        @dbus.service.method('org.freedesktop.DBus.Properties', in_signature='ss', out_signature='v')
        def Get(self, _, key):
            return dbus.UInt32(8)

        @dbus.service.method('org.freedesktop.DBus.Properties', in_signature='s', out_signature='a{sv}')
        def GetAll(self, _):
            return {'MaxAccuracyLevel': dbus.UInt32(8)}

    bus = dbus.bus.BusConnection(address)
    keep = Agent(bus, path)
    dbus.Interface(bus.get_object(NAME, '/org/freedesktop/GeoClue2/Manager', introspect=False), NAME + '.Manager').AddAgent(
        'clock-test', reply_handler=lambda: None, error_handler=lambda e: sys.exit(str(e)))
    GLib.MainLoop().run()
    return keep


class Phone:
    def __init__(self, base, clock):
        self.dir, self.base = tempfile.TemporaryDirectory(), pathlib.Path(base).resolve()
        d = self.dir.name
        (self.base / 'etc/geoclue/conf.d').mkdir(parents=True, exist_ok=True)
        (self.base / 'etc/geoclue/geoclue.conf').write_text(CONFIG % (d + '/nmea'))
        (self.base / 'etc/geolocation').write_text('%f\n%f\n0\n1000\n' % NETWORK)
        self.listen()
        self.peers, self.satellites = [], 0  # s the clock of the satellites is ahead, to pretend another time of day
        self.clock(clock)
        pathlib.Path(d + '/bus.conf').write_text(BUS % (d + '/bus'))
        self.daemon = subprocess.Popen(['dbus-daemon', '--nofork', '--config-file=' + d + '/bus.conf'])
        while not os.path.exists(d + '/bus'):
            time.sleep(0.05)
        env = {**os.environ, 'DBUS_SYSTEM_BUS_ADDRESS': 'unix:path=' + d + '/bus', 'LD_PRELOAD': glob.glob('/usr/lib/*/faketime/libfaketime.so.1')[0],
               'FAKETIME_TIMESTAMP_FILE': d + '/clock', 'FAKETIME_NO_CACHE': '1', 'FAKETIME_DONT_FAKE_MONOTONIC': '1'}
        self.geoclue = subprocess.Popen([str(self.base / 'build/src/geoclue')], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.bus = dbus.bus.BusConnection('unix:path=' + d + '/bus')
        while not self.bus.name_has_owner(NAME):
            time.sleep(0.05)
        self.agent = subprocess.Popen([sys.executable, __file__, 'agent', 'unix:path=' + d + '/bus'])
        call = lambda path, interface: dbus.Interface(self.bus.get_object(NAME, path), interface)
        path = call('/org/freedesktop/GeoClue2/Manager', NAME + '.Manager').CreateClient()
        self.get = lambda p, i, k: call(p, 'org.freedesktop.DBus.Properties').Get(NAME + '.' + i, k)
        self.client = path
        p = call(path, 'org.freedesktop.DBus.Properties')
        p.Set(NAME + '.Client', 'DesktopId', 'clock-test')
        p.Set(NAME + '.Client', 'RequestedAccuracyLevel', dbus.UInt32(8))
        call(path, NAME + '.Client').Start()

    def listen(self):
        path = self.dir.name + '/nmea'
        if os.path.exists(path):
            os.unlink(path)
        self.server = socket.create_server(path, family=socket.AF_UNIX)
        self.server.settimeout(0)

    def connected(self, seconds=0):
        """Whether GeoClue is connected, or is within so many seconds."""
        end = time.monotonic() + seconds
        while True:
            try:
                self.peers.append(self.server.accept()[0])
            except OSError:
                pass
            if self.peers or time.monotonic() >= end:
                return bool(self.peers)
            time.sleep(0.05)

    def hang_up(self, last=b''):
        for p in self.peers:
            p.sendall(last)
            p.close()
        self.peers = []

    def busy(self, seconds=1):
        """Share of the CPU that GeoClue takes."""
        used = lambda: sum(map(int, open('/proc/%d/stat' % self.geoclue.pid).read().rsplit(')', 1)[1].split()[11:13])) / os.sysconf('SC_CLK_TCK')
        before = used()
        time.sleep(seconds)
        return (used() - before) / seconds

    def clock(self, ahead):
        """How many seconds the system clock is ahead of the right time."""
        self.ahead = ahead
        new = self.dir.name + '/clock.new'
        pathlib.Path(new).write_text('%+d' % ahead)
        os.rename(new, self.dir.name + '/clock')

    def fix(self, place, kinds=('GGA', 'RMC'), seconds=3):
        """The receiver knows where it is, once a second."""
        self.connected(3)
        for _ in range(seconds):
            for p in self.peers:
                p.sendall(b''.join(sentence(k, time.time() + self.satellites, place) for k in kinds))
            time.sleep(1)

    def position(self, want):
        """Whether the application is there, and how far the time of the position is from the system clock."""
        end = time.monotonic() + 3
        while time.monotonic() < end:
            where = self.get(self.client, 'Client', 'Location')
            if where != '/':
                at = [float(self.get(where, 'Location', k)) for k in ('Latitude', 'Longitude')]
                if all(abs(a - b) < 1e-5 for a, b in zip(at, want)):
                    return True, abs(int(self.get(where, 'Location', 'Timestamp')[0]) - (time.time() + self.ahead))
            time.sleep(0.1)
        return False, None

    def close(self):
        for p in self.agent, self.geoclue:
            p.terminate(), p.wait()
        self.daemon.terminate(), self.daemon.wait()
        self.server.close()
        self.dir.cleanup()


def connection(base, last=b'', away=0):
    """The service ends, after so many bytes more; nobody listens for some seconds."""
    phone = Phone(base, 0)
    try:
        phone.fix(HERE, seconds=1)
        if not phone.position(HERE)[0]:
            return 'the fix does not reach the application'
        if callable(last):
            last = last()
        if away:
            phone.server.close()
        phone.hang_up(last)
        if (share := phone.busy()) > 0.2:
            return 'GeoClue takes %d %% of the CPU after the end of the connection' % (share * 100)
        if last.endswith(b'\n') and not phone.position(LAST)[0]:
            return 'the last position is lost'
        if away:
            time.sleep(away)
            phone.listen()
        if not phone.connected(8):
            return 'GeoClue does not connect again'
        phone.fix(THERE, seconds=1)
        return None if phone.position(THERE)[0] else 'no position after the new connection'
    finally:
        phone.close()


def empty_lines(base):
    phone = Phone(base, 0)
    try:
        phone.fix(HERE, seconds=1)
        peer, = phone.peers
        phone.peers = []
        for piece in b'\r\n', b'\n\n\r\n', b'\r', b'\n', b'\r\n' + sentence('GGA', time.time(), THERE)[:20]:
            peer.sendall(piece)
            time.sleep(0.2)
        peer.sendall(b'\r\n' + sentence('GGA', time.time(), LAST) + b'\r\n\r\n')
        if not phone.position(LAST)[0]:
            return 'no position after empty lines'
        if (share := phone.busy()) > 0.2:
            return 'GeoClue takes %d %% of the CPU after empty lines' % (share * 100)
        return 'GeoClue gave up the connection' if phone.connected(6) else None
    finally:
        phone.close()


def scenario(base, clock, steps):
    midnight = clock == 'midnight'
    if midnight:  # the day begins now, with the fix measured on the day before
        clock = 86400 - int(time.time()) % 86400
    phone = Phone(base, clock)
    if midnight:
        phone.satellites = clock - 4
    try:
        if not phone.position(NETWORK)[0]:
            return 'no position from the network'
        for step in steps:
            if isinstance(step, int):
                phone.clock(step)
                continue
            place, *kinds = step
            phone.fix(place, *kinds)
            there, off = phone.position(place)
            if not there:
                return 'the fix does not reach the application'
            if off > 10:
                return 'the time of the position is %d s off the system clock' % off
        return None
    finally:
        phone.close()


HOUR, THERE, LAST = 3600, (10.02, 20.02), (10.03, 20.03)
SCENARIOS = {
    'right clock': (0, (HERE,), (THERE,)),
    '30 s ahead': (30, (HERE,)),
    '30 s late': (-30, (HERE,)),
    '1 h ahead': (HOUR, (HERE,), (THERE,)),
    '1 h late': (-HOUR, (HERE,), (THERE,)),
    '12 h ahead': (12 * HOUR, (HERE,)),
    '100 days late': (-100 * 86400 - 2 * HOUR, (HERE,)),
    'right clock, past midnight': ('midnight', (HERE, ('GGA', 'RMC'), 5)),
    '1 h ahead, set right before the fix': (HOUR, 0, (HERE,)),
    '1 h ahead, set right after the fix': (HOUR, (HERE,), 0, (THERE,)),
    '1 h late, set right after the fix': (-HOUR, (HERE,), 0, (THERE,)),
    'only RMC, 1 h ahead, set right after the fix': (HOUR, (HERE, ('RMC',)), 0, (THERE, ('RMC',))),
}

CONNECTION = {
    'connection closed': lambda base: connection(base),
    'connection closed right after a position': lambda base: connection(base, lambda: sentence('GGA', time.time(), LAST)),
    'connection closed within a sentence': lambda base: connection(base, b'$GPGGA,12'),
    'connection closed, service away for a while': lambda base: connection(base, away=6),
    'empty lines': empty_lines,
}

if __name__ == '__main__':
    if sys.argv[1:2] == ['agent']:
        agent(sys.argv[2])
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    failed = 0
    cases = {**{name: functools.partial(scenario, clock=c, steps=s) for name, (c, *s) in SCENARIOS.items()}, **CONNECTION}
    for name, case in cases.items():
        if sys.argv[2:] and not name.startswith(tuple(sys.argv[2:])):
            continue
        wrong = case(sys.argv[1])
        failed += bool(wrong)
        print('%-4s %s%s' % ('FAIL' if wrong else 'ok', name, ': ' + wrong if wrong else ''), flush=True)
    sys.exit(bool(failed))
