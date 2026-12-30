#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Builds NetworkManager with the patches of this recipe for the bearer tests (run.py), natively and into a directory of
# its own, with ModemManager support and little else. Nothing is installed outside of it, no package is built.
# usage: build.sh <orig.tar.*> <new directory> [last patch number, default all]
set -eu
[ $# -ge 2 ] || { sed -n '5s/^# //p' "$0"; exit 2; }
orig=$(realpath "$1"); dir=$2; last=${3:-9999}
recipe=$(cd "$(dirname "$0")/../.." && pwd)
[ ! -e "$dir" ] || { echo "$dir exists"; exit 2; }
mkdir -p "$dir/src"; dir=$(cd "$dir" && pwd)
tar -xf "$orig" -C "$dir/src" --strip-components=1
for p in "$recipe"/patches/*.patch; do
	n=$(basename "$p"); n=${n%%-*}
	[ "$n" -le "$last" ] || continue
	patch -d "$dir/src" -p1 --fuzz=0 -s < "$p"
done
# A request to connect without a reply is given up after 10 s instead of 200 s.
grep -q '^#define MODEM_CONNECT_TIMEOUT_SECS 200$' "$dir/src/src/core/devices/wwan/nm-modem-broadband.c"
sed -i 's/^#define MODEM_CONNECT_TIMEOUT_SECS 200$/#define MODEM_CONNECT_TIMEOUT_SECS 10/' "$dir/src/src/core/devices/wwan/nm-modem-broadband.c"
${MESON:-meson} setup "$dir/build" "$dir/src" --prefix="$dir/inst" --libdir=lib --sysconfdir="$dir/inst/etc" --localstatedir="$dir/inst/var" \
	-Druntime_dir=/run -Dudev_dir="$dir/inst/udev" -Ddbus_conf_dir="$dir/inst/dbus" -Dsystemdsystemunitdir=no \
	-Dsystemdsystemgeneratordir=no -Dsession_tracking=no -Dsession_tracking_consolekit=false -Dpolkit=false -Dselinux=false \
	-Dsystemd_journal=false -Dlibaudit=no -Dwifi=false -Dppp=false -Dmodem_manager=true -Dofono=false -Dteamdctl=false \
	-Dovs=false -Dnmcli=false -Dnmtui=false -Dnm_cloud_setup=false -Dbluez5_dun=false -Dconcheck=false \
	-Difupdown=false -Dmodify_system=false -Debpf=false -Dclat=false -Dnbft=false -Dintrospection=false -Dvapi=false \
	-Ddocs=false -Dtests=no -Dqt=false -Dreadline=none -Dfirewalld_zone=false -Dman=false -Dcrypto=gnutls \
	>"$dir/setup.log" 2>&1 || { tail -20 "$dir/setup.log"; exit 1; }
ninja -C "$dir/build" >"$dir/build.log" 2>&1 || { grep -A5 'error' "$dir/build.log" | head -40; exit 1; }
ninja -C "$dir/build" install >"$dir/install.log" 2>&1 || { tail -20 "$dir/install.log"; exit 1; }
echo "$dir/inst"
