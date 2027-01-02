#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Telephony tests of this repository in one command: builds what is needed and runs every suite next to each other.

usage: run.py [suite...] [--with PACKAGE=COMMIT]... [--near PACKAGE] [--repeat N] [--list]

Without arguments everything runs, which is what counts before a merge: programs that only meet on the phone are
tested together, so a change in one of them can break the suite of another. --near is for the work in between: the
suites a package takes part in.

Programs under test are built from the recipes as they are in the working tree, with the patches, natively, and are kept by
the content of their recipe in $TELEPHONY_OUT (default: out/telephony): a second run builds nothing. --with takes the
recipe of a package from another commit, e.g. to see that a suite fails with the version before a correction; the
tests are always those of the working tree. The packages of the suites "phone", "dialer" and "hfp" are the ones of
"./bau.sh bau" for this architecture, from $PAKETE_OUT or from the directory --debs names (the artifacts of a CI run).

The suites run in containers without a network, with buses, processes and devices of their own. Nothing of this computer is
used or changed. Result: 0 good, 1 a suite failed, 2 something could not be built or run. A suite is never repeated to
make it pass.
"""

import argparse
import atexit
import concurrent.futures
import glob
import hashlib
import os
import re
import shutil
import signal
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
OUT = os.path.abspath(os.environ.get("TELEPHONY_OUT", os.path.join(REPO, "out/telephony")))
MEMORY = os.environ.get("TELEPHONY_MEMORY", "8g")
IMAGES = {}
CORES = len(os.sched_getaffinity(0))
CPUS = ["--cpuset-cpus", os.environ["TELEPHONY_CPUS"]] if "TELEPHONY_CPUS" in os.environ else []     # e.g. 0-3: as on a small runner
if CPUS:
    CORES = sum(int(r.split("-")[-1]) - int(r.split("-")[0]) + 1 for r in CPUS[1].split(","))
# The tests mostly wait, but some measure time: on a small computer fewer suites and scenarios at the same time.
MANY, ABREAST = min(24, 3 * CORES), 99 if CORES >= 8 else 3
LONG = ["channel", "ussd", "calls", "phone", "q6voiced"]        # the long ones first
ALONE = ["lisbon-wlan"]     # measures milliseconds: after all others
# The settings and WirePlumber scripts the phone has besides the packages
BASE = "https://github.com/masterxq/tuxling-base.git"
LABEL = "telephony-tests=%d" % os.getpid()

# Builds: name -> (recipe, stage of the Dockerfile, script). In the script $RECIPE is the recipe, $ORIG the source, $DIR the new directory.
UNPACK = 'mkdir -p $DIR/src && tar -xf $ORIG -C $DIR/src --strip-components=1\n' \
         'for p in $RECIPE/patches/*.patch; do [ ! -e "$p" ] || patch -d $DIR/src -p1 --fuzz=0 -s < "$p"; done\n'
BUILDS = {
    "mm": ("modemmanager", "modem", "sh $RECIPE/tests/calls/build.sh $ORIG $DIR"),
    "mm-ims": ("modemmanager", "modem", "sh $RECIPE/tests/ims/build.sh $ORIG $DIR"),
    "nm": ("network-manager", "modem", "sh $RECIPE/tests/bearers/build.sh $ORIG $DIR"),
    "imsd": ("imsd", "ims", UNPACK + "mkdir $DIR/build && make -s -j$(nproc) -C $DIR/build -f $RECIPE/debian/build.mk SRC=$DIR/src all"),
    "lisbon-ims": ("lisbon-ims", "ims", UNPACK + "make -s -j$(nproc) -C $DIR/src all build/shim.so build/test-ims build/test-wlan"),
    "q6voiced": ("qcom-phone-utils", "modem", UNPACK + "ls $RECIPE/patches > $DIR/patches.txt\n"
                 "cc -O2 -o $DIR/q6voiced $DIR/src/subprojects/q6voiced/q6voiced.c $(pkg-config --cflags --libs dbus-1 alsa)\n"
                 "cc -shared -fPIC -o $DIR/alsa.so $RECIPE/tests/q6voiced/alsa.c"),
}
BUILDS["spacebar"] = ("spacebar", "messages", UNPACK + "cmake -G Ninja -S $DIR/src -B $DIR/build -DCMAKE_BUILD_TYPE=Debug -DLINAUTO=OFF -DBUILD_TESTING=OFF && "
                      "ninja -C $DIR/build spacebar-daemon")
MM, LISBON = "modemmanager/tests/", "{lisbon-ims}/src"
# Suites: name -> (stage, builds, command, packages whose change it is about). {name} is the directory of a build.
SUITES = {
    "calls": ("modem", ["mm"], "python3 /r/" + MM + "calls/run.py {mm}/build -j {many}", ["modemmanager"]),
    "ussd": ("modem", ["mm"], "python3 /r/" + MM + "ussd/run.py {mm}/build -j {many}", ["modemmanager"]),
    "bearers": ("modem", ["mm"], "python3 /r/" + MM + "bearers/run.py {mm}/build -j 12", ["modemmanager"]),
    "bearers-ims": ("modem", ["mm"], "python3 /r/" + MM + "bearers/ims.py {mm}/build -j 12", ["modemmanager"]),
    "ims": ("modem", ["mm-ims"], "python3 /r/" + MM + "ims/run.py {mm-ims}/build -j 12", ["modemmanager"]),
    "units": ("modem", ["mm"], "meson test -C {mm}/build --no-rebuild --print-errorlogs", ["modemmanager"]),
    "channel": ("modem", ["mm"], "python3 /r/" + MM + "channel/run.py {mm}/build -j {many}", ["modemmanager", "imsd"]),
    "network-manager": ("modem", ["nm", "mm"], "cp -r {nm}/inst /tmp/nm && mount --bind /tmp/nm {nm}/inst && "   # its plugins have to belong to root
                        "python3 /r/network-manager/tests/bearers/run.py {nm}/inst {mm}/build -j 12", ["network-manager", "modemmanager"]),
    "imsd": ("ims", ["imsd"], "make -s -C {imsd}/build -f /r/imsd/debian/build.mk SRC={imsd}/src check", ["imsd"]),
    "lisbon-ims": ("ims", ["lisbon-ims"], "sh -c 'cd " + LISBON + " && ./build/test-ims && ./build/test-wlan'", ["lisbon-ims", "imsd"]),
    "lisbon-wlan": ("ims", ["lisbon-ims"], "sh -c 'cd " + LISBON + " && python3 -B tests/service/wlan.py build/lisbon-wlan build/shim.so'", ["lisbon-ims", "imsd"]),
    "wlan-loss": ("ims", ["lisbon-ims"], "python3 /r/tests/telephony/wlan_loss.py " + LISBON, ["lisbon-ims"]),
    "q6voiced": ("modem", ["q6voiced"], "python3 /r/qcom-phone-utils/tests/q6voiced/run.py {q6voiced}/q6voiced {q6voiced}/alsa.so "
                 "--patches {q6voiced}/patches.txt", ["qcom-phone-utils", "modemmanager"]),
}
SUITES["spacebar"] = ("messages", ["spacebar"], "python3 /r/spacebar/tests/messages/run.py {spacebar}/build/bin/spacebar-daemon", ["spacebar"])


# Suites with the programs as packages, all of them in one system: name -> (command, packages whose change it is about)
PROGRAMS = ["kf6-knotifications", "kf6-kpeople", "plasma-dialer", "pipewire", "wireplumber", "callaudiod"]
PACKAGES = PROGRAMS + ["modemmanager", "network-manager", "imsd", "lisbon-ims", "qcom-phone-utils"]
# which .deb of them: those the image has from Debian, and these
OWN = "imsd lisbon-ims qcom-phone-utils lisbon-mm-plugin-mtk-eccci"
SHIPPED = {
    "phone": ("gcc -shared -fPIC -O1 $(pkg-config --cflags libpipewire-0.3) -o /tmp/card.so /r/tests/telephony/card.c && "
              "python3 /r/tests/telephony/phone.py {mm}/build /tmp/card.so -j {many} --base {base} --keep-failed {logs}/phone", PROGRAMS + ["modemmanager"]),
    # the directory of a build, as the test wants it
    "dialer": ("mkdir -p /b/bin /b/plasma-dialer/src && ln -s $(dpkg -L plasma-dialer | grep -E '/(modem-daemon|kde-telephony-daemon)$') /b/bin/ && "
               "ln -s /usr/share/knotifications6/plasma-dialer.notifyrc /b/plasma-dialer/src/ && "
               "python3 /r/plasma-dialer/tests/calls/run.py /b -j 12", ["plasma-dialer"]),
    "hfp": ("python3 /r/pipewire/tests/hfp/run.py /usr/lib/$(gcc -dumpmachine)/spa-0.2 -j 12 "
            "--modem-daemon $(dpkg -L plasma-dialer | grep '/modem-daemon$')", ["pipewire", "plasma-dialer"]),
    "update": ("python3 /r/tests/telephony/update.py /debs", PACKAGES),
}
# Tests that come with a branch of their own: until it is merged the suite is left out, and says so.
if not os.path.exists(os.path.join(REPO, "pipewire/tests/hfp")):
    del SHIPPED["hfp"]
ABSENT = [] if "hfp" in SHIPPED else ["hfp (pipewire/tests/hfp)"]
SUITES.update({n: ("phone", ["mm"] if "{mm}" in c else [], c, about) for n, (c, about) in SHIPPED.items()})
# The jobs of a CI run, which build and run next to each other; together they have every suite.
GROUPS = {"channel": ["channel"], "modemmanager": ["calls", "ussd", "bearers", "bearers-ims", "ims", "units"], "messages": ["spacebar"],
          "packages": list(SHIPPED)}
GROUPS["services"] = [n for n in SUITES if not any(n in g for g in GROUPS.values())]
# A change in one of these is tested with everything.
CONCERNED = sorted({p for s in SUITES.values() for p in s[3]} | {"tests"})


class Broken(Exception):
    """Not a failed test: something could not be built or started."""


def sh(*args, **kw):
    p = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, **kw)
    if p.returncode:
        raise Broken("%s: %s" % (" ".join(args)[:120], "\n".join(p.stdout.strip().splitlines()[-25:])))
    return p.stdout.strip()


def stop():
    """What still runs when this program ends."""
    left = subprocess.run(["docker", "ps", "-q", "--filter", "label=" + LABEL], stdout=subprocess.PIPE, text=True).stdout.split()
    if left:
        subprocess.run(["docker", "kill", *left], stdout=subprocess.DEVNULL)


def image(stage):
    IMAGES[stage] = "pocket-debs-telephony-" + stage
    sh("docker", "build", "-q", "--target", stage, "-t", IMAGES[stage], HERE)


def container(stage, script, mounts=(), root=False, limit=900):
    """One container without a network; root there means: may make namespaces and net devices of its own."""
    args = ["docker", "run", "--rm", "--init", "--label", LABEL, "--network", "none", "--memory", MEMORY, *CPUS, "-e", "PYTHONDONTWRITEBYTECODE=1", "-e", "HOME=/tmp",
            "-v", OUT + ":" + OUT, "-v", REPO + ":/r:ro", *mounts]
    if root:
        args += ["--cap-add", "NET_ADMIN", "--cap-add", "SYS_ADMIN", "--cap-add", "NET_BROADCAST", "--cap-add", "BPF",
                 "--security-opt", "apparmor=unconfined",
                 "--security-opt", "systempaths=unconfined", "--device", "/dev/net/tun"]
    else:
        args += ["-u", "%d:%d" % (os.getuid(), os.getgid()), "-e", "CCACHE_DIR=" + OUT + "/ccache", "-e", "CCACHE_MAXSIZE=1G",
                 "-e", "PATH=/usr/lib/ccache:/usr/sbin:/usr/bin:/sbin:/bin"]
    return args + [IMAGES[stage], "timeout", "-k", "5", str(limit), "sh", "-c", script]


def recipe(package, commit):
    """A copy of the recipe, with the tests of the working tree, and the key of its content."""
    copy = os.path.join(OUT, "recipes", "%s-%s" % (package, os.getpid()))
    shutil.rmtree(copy, ignore_errors=True)
    os.makedirs(copy)
    if commit:
        tar = subprocess.run(["git", "-C", REPO, "archive", commit, package], stdout=subprocess.PIPE, check=False)
        if tar.returncode:
            raise Broken("no %s in %s" % (package, commit))
        subprocess.run(["tar", "-x", "-C", copy, "--strip-components=1"], input=tar.stdout, check=True)
        shutil.rmtree(copy + "/tests", ignore_errors=True)
        if os.path.isdir(os.path.join(REPO, package, "tests")):
            shutil.copytree(os.path.join(REPO, package, "tests"), copy + "/tests")
    else:
        shutil.copytree(os.path.join(REPO, package), copy, dirs_exist_ok=True)
    key = hashlib.sha256()
    for root, dirs, files in os.walk(copy):
        dirs.sort()
        for f in sorted(files):
            path = os.path.relpath(os.path.join(root, f), copy)
            # of the tests only what goes into the build
            if path.startswith("tests/") and not re.search(r"\.(sh|c)$", path) or "__pycache__" in path:
                continue
            key.update(path.encode() + b"\0" + open(os.path.join(root, f), "rb").read() + b"\0")
    return copy, key


def build(name, commits):
    package, stage, script = BUILDS[name]
    copy, key = recipe(package, commits.get(package))
    try:
        key.update(script.encode() + open(os.path.join(HERE, "Dockerfile"), "rb").read())
        done = os.path.join(OUT, "builds", "%s-%s" % (name, key.hexdigest()[:16]))
        if os.path.exists(done + "/complete"):
            os.utime(done)
            return done, 0
        start = time.monotonic()
        orig = sh(os.path.join(REPO, "bau.sh"), "source", package, env={
            **os.environ, "PAKETE_OUT": os.environ.get("PAKETE_OUT", REPO + "/out"), "PAKETE_REZEPTE": rezepte(package, copy)}).splitlines()[-1]
        shutil.copy(orig, copy)
        shutil.rmtree(done, ignore_errors=True)
        os.makedirs(OUT + "/ccache", exist_ok=True)
        # the scripts want a new directory; the name stays, as programs know where they were built
        sh(*container(stage, "set -e; RECIPE=%s ORIG=%s DIR=%s\n%s" % (copy, os.path.join(copy, os.path.basename(orig)), done, script)))
        open(done + "/complete", "w").close()
        return done, time.monotonic() - start
    finally:
        shutil.rmtree(copy, ignore_errors=True)


def rezepte(package, copy):
    """A directory of recipes with only this one, for bau.sh."""
    d = copy + "/.only"
    os.makedirs(d)
    shutil.copy(os.path.join(REPO, "pakete.conf"), d)
    os.symlink(copy, os.path.join(d, package))
    return d


def packages(commits, given):
    """An image with the packages of this repository installed, from "given" or built by bau.sh; the name has the key of their content."""
    files = []
    if given:
        for p in PACKAGES:
            found = glob.glob(os.path.join(given, p + "_*", "*.deb"))
            if not found:
                raise Broken("no %s in %s" % (p, given))
            files += found
    else:
        for p in PACKAGES:
            files += glob.glob(debs(p, commits) + "/*.deb")
    files = sorted(f for f in files if not re.search(r"-(dbgsym|doc)_", f))
    # only what is installed already, in the version of this repository
    install = ("FROM pocket-debs-telephony-phone\nCOPY *.deb /debs/\n"
               "RUN cd /debs && apt-get update -qq && apt-get install -y -qq --no-install-recommends --allow-downgrades "
               "$(for f in *.deb; do p=$(dpkg-deb -f $f Package); case \" " + OWN + " \" in *\" $p \"*) echo ./$f ;; "
               "*) dpkg -s $p > /dev/null 2>&1 && echo ./$f || rm $f ;; esac; done)\n")
    with open(os.path.join(HERE, "Dockerfile"), "rb") as f:
        key = hashlib.sha256(f.read() + install.encode())
    for f in files:
        with open(f, "rb") as d:
            key.update(d.read())
    name = "pocket-debs-telephony-packages:" + key.hexdigest()[:16]
    if subprocess.run(["docker", "image", "inspect", name], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode:
        d = os.path.join(OUT, "recipes", "debs-%d" % os.getpid())
        os.makedirs(d)
        try:
            for f in files:
                shutil.copy(f, d)
            with open(d + "/Dockerfile", "w") as f:
                f.write(install)
            sh("docker", "build", "-q", "-t", name, d)
        finally:
            shutil.rmtree(d, ignore_errors=True)
        # the new one can be the oldest in the list: from the cache it has the date of its first build
        old = [i for i in sh("docker", "images", "--format", "{{.Repository}}:{{.Tag}}", "pocket-debs-telephony-packages").splitlines() if i != name][3:]
        subprocess.run(["docker", "rmi", *old], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return name


def debs(package, commits):
    """The directory with the packages of a recipe for this computer, built by bau.sh unless it is there. Packages it builds on come first."""
    bau, arch = os.path.join(REPO, "bau.sh"), sh("dpkg", "--print-architecture")
    with open(os.path.join(REPO, package, "paket.conf")) as f:
        needs = [q for l in f if l.startswith("BAUT_AUF=") for q in l.split("=")[1].strip().strip('"').split()]
    first = [debs(q, commits) for q in needs]
    work = os.path.join(OUT, "recipes", "%s-deb-%d" % (package, os.getpid()))
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    try:
        shutil.copy(os.path.join(REPO, "pakete.conf"), work)
        for q in [package] + needs:
            os.rename(recipe(q, commits.get(q))[0], os.path.join(work, q))
        shared = os.environ.get("PAKETE_OUT", REPO + "/out")
        os.makedirs(work + "/out")
        for d in ("dl", "git", "ccache"):
            os.makedirs(os.path.join(shared, d), exist_ok=True)
            os.symlink(os.path.join(shared, d), os.path.join(work, "out", d))
        env = {**os.environ, "PAKETE_REZEPTE": work, "PAKETE_OUT": work + "/out", "PAKETE_ARCH": arch, "PAKETE_ERGEBNIS": work + "/result"}
        key = re.search(r"^schluessel=(\w+)", sh(bau, "schluessel", package, env=env), re.M).group(1)
        done = os.path.join(OUT, "debs", "%s-%s" % (package, key))
        if not glob.glob(done + "/*.deb"):
            start = time.monotonic()
            for d in first:
                sh(bau, "einlegen", d, env=env)
            sh(bau, "bau", package, env=env)
            os.makedirs(OUT + "/debs", exist_ok=True)
            shutil.rmtree(done, ignore_errors=True)
            shutil.move(os.path.join(work, "result", package), done)
            print("built  %-16s %.0f s" % (package + ".deb", time.monotonic() - start), flush=True)
        os.utime(done)
        return done
    finally:
        shutil.rmtree(work, ignore_errors=True)


def base(given):
    """The tree of tuxling-base: main as it is now, or as it was the last time if it can not be reached."""
    if given:
        source = os.path.abspath(given)
        if not os.path.isdir(source + "/common/files"):
            raise Broken("no tuxling-base in " + source)
        copy = os.path.join(OUT, "base-given")      # the containers see only OUT
        shutil.rmtree(copy, ignore_errors=True)
        for d in "common/files/usr/share/wireplumber", "devices/lisbon/files/usr/share/wireplumber":
            shutil.copytree(os.path.join(source, d), os.path.join(copy, d))
        return copy
    tree = os.path.join(OUT, "base")
    if not os.path.isdir(tree):
        sh("git", "clone", "-q", "--depth", "1", BASE, tree)
    else:
        try:
            sh("git", "-C", tree, "fetch", "-q", "--depth", "1", "origin", "main", timeout=60)
            sh("git", "-C", tree, "checkout", "-q", "--detach", "FETCH_HEAD")
        except (Broken, subprocess.TimeoutExpired):
            print("tuxling-base: not reached, as of " + sh("git", "-C", tree, "log", "-1", "--format=%cs"))
    return tree


def tidy():
    """Builds nobody used for two weeks go."""
    for d in glob.glob(OUT + "/builds/*") + glob.glob(OUT + "/debs/*"):
        if time.time() - os.stat(d).st_mtime > 14 * 86400:
            shutil.rmtree(d, ignore_errors=True)


def suite(name, dirs, logs):
    stage, _, command, _ = SUITES[name]
    for n, d in dirs.items():
        command = command.replace("{%s}" % n, d)
    command = command.replace("{many}", str(MANY)).replace("{logs}", logs)
    start = time.monotonic()
    args = container(stage, command, root=True)
    if name == "update":        # with systemd, which has to be the first process; the result comes through its exit code
        args.remove("--init")
        output = os.path.join(logs, "update.out")
        open(output, "w").close()
        i = args.index(IMAGES[stage])
        args[i:] = ["-v", output + ":/output", IMAGES[stage], "sh", "/r/tests/telephony/systemd.sh", command]
    p = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", timeout=900)
    text = p.stdout
    if name == "update":
        with open(output) as f:
            text += f.read()
        os.unlink(output)
    with open(os.path.join(logs, name + ".log"), "w") as f:
        f.write(text)
    return p.returncode, time.monotonic() - start, text


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("suite", nargs="*", help=", ".join(SUITES))
    p.add_argument("--with", dest="commits", action="append", default=[], metavar="PACKAGE=COMMIT")
    p.add_argument("--debs", metavar="DIR", help="packages that are built already, each in DIR/<recipe>_<version>/")
    p.add_argument("--base", metavar="DIR", help="tree of tuxling-base (default: its main)")
    p.add_argument("--near", metavar="PACKAGE", action="append", default=[])
    p.add_argument("--repeat", type=int, default=1, help="run everything N times, to find tests that fail without a reason")
    p.add_argument("--list", action="store_true")
    p.add_argument("--packages", action="store_true", help="only list the recipes whose packages the suites take")
    p.add_argument("--concerns", metavar="COMMIT", help="only say whether what changed since COMMIT has to do with telephony: yes or no")
    p.add_argument("--group", choices=sorted(GROUPS), help="the suites of one CI job")
    p.add_argument("--prepare", action="store_true", help="only build what does not need the packages")
    a = p.parse_args()
    if a.list:
        for n, s in SUITES.items():
            print("%-16s %s" % (n, " ".join(s[3])))
        return 0
    if a.packages:
        print("\n".join(PACKAGES))
        return 0
    if a.concerns:
        changed = {f.split("/")[0] for f in sh("git", "-C", REPO, "diff", "--name-only", a.concerns + "...HEAD").splitlines()}
        print("yes" if changed & set(CONCERNED) else "no")
        return 0
    for n in ABSENT:
        print("not in this tree: " + n)
    names = a.suite or [n for n, s in SUITES.items() if (not a.near or set(a.near) & set(s[3]))
                        and (not a.group or n in GROUPS[a.group])]
    unknown = [n for n in names if n not in SUITES]
    if unknown or not names:
        p.error("no such suite: " + " ".join(unknown or a.near))
    names.sort(key=lambda n: LONG.index(n) if n in LONG else len(LONG))
    commits = dict(c.split("=", 1) for c in a.commits)
    logs = os.path.join(OUT, "logs")
    os.makedirs(logs, exist_ok=True)
    tidy()
    start = time.monotonic()
    try:
        for stage in sorted({SUITES[n][0] for n in names} | {BUILDS[b][1] for n in names for b in SUITES[n][1]}):
            image(stage)
        ready, dirs = time.monotonic(), {}
        if "phone" in IMAGES and not a.prepare:
            IMAGES["phone"] = packages(commits, a.debs)
            if "phone" in names:
                dirs["base"] = base(a.base)
        for n in sorted({b for s in names for b in SUITES[s][1]}):
            dirs[n], took = build(n, commits)
            print("built  %-16s %s" % (n, "%.0f s" % took if took else "before"), flush=True)
    except Broken as e:
        print("BROKEN %s" % e)
        return 2
    if a.prepare:
        print("prepared in %.0f s" % (time.monotonic() - start))
        return 0
    print("images %.0f s, builds %.0f s" % (ready - start, time.monotonic() - ready), flush=True)
    failed, start = [], time.monotonic()
    for _ in range(a.repeat):
        for some in [n for n in names if n not in ALONE], [n for n in names if n in ALONE]:
            with concurrent.futures.ThreadPoolExecutor(min(ABREAST, len(some) or 1)) as pool:
                jobs = {pool.submit(suite, n, dirs, logs): n for n in some}
                for job in concurrent.futures.as_completed(jobs):
                    rc, took, text = job.result()
                    print("%s %-16s %.0f s" % ("FAILED" if rc else "ok    ", jobs[job], took), flush=True)
                    if not rc:
                        print("".join("       %s\n" % l[:300] for l in text.splitlines() if re.match(r"(known|later) ", l)), end="", flush=True)
                    else:
                        failed.append(jobs[job])
                        lines = [l for l in text.splitlines() if re.match(r"(\S+ +FAIL|FAIL|known|Traceback|\w*Error|later|    \S)", l)] or text.splitlines()[-15:]
                        print("\n".join("       " + l[:400] for l in lines[:25]), flush=True)
    print("%s, tests %.0f s, logs in %s" % ("FAILED: " + " ".join(failed) if failed else "all good", time.monotonic() - start, logs))
    return 1 if failed else 0


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, lambda *a: sys.exit(2))
    atexit.register(stop)
    sys.exit(main())
