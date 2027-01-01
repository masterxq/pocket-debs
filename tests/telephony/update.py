#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""An update of the packages on a running system: what ran runs on, and the packages have what we build them for.

usage: update.py <directory with the .deb files>        in the container of run.py, with systemd, as root

The packages are installed already; installing them anew goes through the same maintainer scripts as an update. Every
service of them, for the system and for the user, is a plain "sleep" here, so none needs its hardware: this is about
the scripts, not about the programs.
"""

import fnmatch
import glob
import os
import re
import subprocess
import sys
import time

USER = "phone"
# What was missing in a package once, or would be without a word: a file, or a library a program has to be linked with.
CONTENT = [
    ("plasma-dialer", "*/libexec/kde-telephony-daemon", "libwireplumber-0.5"),     # the choice of the sound output
    ("lisbon-mm-plugin-mtk-eccci", "*/ModemManager/libmm-plugin-mtk-eccci.so", None),
    ("libspa-0.2-bluetooth", "*/spa-0.2/bluez5/libspa-bluez5.so", "libdbus-1"),
]
# started by D-Bus when somebody needs them, and end by themselves
ON_DEMAND = ["NetworkManager-dispatcher.service", "nm-priv-helper.service"]


def sh(*args, check=True):
    p = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if check and p.returncode:
        sys.exit("FAILED %s: %s" % (" ".join(args), p.stdout[-3000:]))
    return p.stdout


def files(package):
    return [f for f in sh("dpkg", "-L", package, check=False).splitlines() if os.path.isfile(f)]


def main():
    debs = sorted(glob.glob(sys.argv[1] + "/*.deb"))
    names = {sh("dpkg-deb", "-f", d, "Package").strip(): d for d in debs}
    names = {n: d for n, d in names.items() if "ok installed" in sh("dpkg-query", "-W", "-f", "${Status}", n, check=False)}
    failed = []
    for package, pattern, library in CONTENT:
        found = [f for f in files(package) if fnmatch.fnmatch(f, pattern)]
        if not found:
            failed.append("%s has no %s" % (package, pattern))
        elif library and library not in sh("ldd", found[0]):
            failed.append("%s is not linked with %s" % (found[0], library))

    units = []      # (systemctl, name)
    sh("useradd", "-m", USER, check=False)
    sh("loginctl", "enable-linger", USER)
    for _ in range(50):
        if "running" in sh("systemctl", "--user", "-M", USER + "@", "is-system-running", check=False) + sh("loginctl", "show-user", USER, check=False):
            break
        time.sleep(0.2)
    for package in names:
        for f in files(package):
            m = re.fullmatch(r"(?:/usr)?/lib/systemd/(system|user)/([^/]+\.service)", f)
            if not m or m.group(2) in ON_DEMAND or os.path.islink(f) or "Type=oneshot" in open(f).read():
                continue
            ctl = ["systemctl"] if m.group(1) == "system" else ["systemctl", "--user", "-M", USER + "@"]
            os.makedirs("/etc/systemd/%s/%s.d" % m.groups(), exist_ok=True)
            with open("/etc/systemd/%s/%s.d/test.conf" % m.groups(), "w") as d:
                # empty: the lists of the unit begin anew
                d.write("[Unit]\nRequisite=\nRequires=\nBindsTo=\nConditionPathExists=\nConditionUser=\nConditionFirmware=\nAssertPathExists=\n"
                        "[Service]\nType=exec\nExecStartPre=\nExecStart=\nExecStartPost=\nExecReload=\nExecStop=\nExecStart=/bin/sleep infinity\n"
                        "Restart=no\nUser=\nGroup=\nDynamicUser=no\nNotifyAccess=none\nWatchdogSec=0\n")
            units.append((ctl, m.group(2).replace("@.", "@1."), package))
    sh("systemctl", "daemon-reload")
    sh("systemctl", "--user", "-M", USER + "@", "daemon-reload")
    before = {}
    for ctl, name, package in units:
        out = sh(*ctl, "start", name, check=False)
        before[name, len(ctl)] = state(ctl, name)
        if before[name, len(ctl)][0] != "active":
            failed.append("%s does not start here: %s %s" % (name, out.strip()[:200], sh(*ctl, "status", name, check=False)[-400:]))
    print(sh("env", "DEBIAN_FRONTEND=noninteractive", "dpkg", "-i", "--force-confold", *names.values())[-1:], end="")
    time.sleep(1)
    for ctl, name, package in units:
        now = state(ctl, name)
        if now != before[name, len(ctl)]:
            failed.append("%s (%s): %s before the update, %s after it" % (name, package, " ".join(before[name, len(ctl)]), " ".join(now)))
    for f in failed:
        print("FAILED " + f)
    print("%d packages, %d services, %d failed" % (len(names), len(units), len(failed)))
    return 1 if failed else 0


def state(ctl, name):
    return sh(*ctl, "is-active", name, check=False).strip().splitlines()[-1], (sh(*ctl, "is-enabled", name, check=False).strip().splitlines() or ["-"])[-1]


if __name__ == "__main__":
    sys.exit(main())
