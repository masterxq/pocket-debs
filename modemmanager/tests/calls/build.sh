#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Builds ModemManager with the patches of this recipe and the plugin mtk-eccci for the call tests (run.py), natively
# and into a directory of its own. Nothing is installed, no package is built.
# usage: build.sh <orig.tar.xz> <new directory> [last patch number, default all]
# MESON_OPTIONS: more options for meson setup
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
cp -r "$recipe/dateien/." "$dir/src/"
# The device id of the test profile unchanged: the plugin takes the SIM slot from it (mtk-eccci-sim<n>), and only the
# modem object of a SIM without the data role does without net ports.
grep -q '"/virtual/%s", id' "$dir/src/src/mm-base-manager.c"
sed -i 's|"/virtual/%s", id|"%s", id|' "$dir/src/src/mm-base-manager.c"
# Net ports in the test profile, for the bearers: a virtual port named ccmni<n> is one.
grep -q ' port = base_modem_create_virtual_port (self, name);' "$dir/src/src/mm-base-modem.c"
sed -i 's|port = base_modem_create_virtual_port (self, name);|port = (g_str_has_prefix (name, "ccmni") ? base_modem_create_net_port : base_modem_create_virtual_port) (self, name);|' \
	"$dir/src/src/mm-base-modem.c"
${MESON:-meson} setup "$dir/build" "$dir/src" --prefix="$dir/inst" --auto-features=disabled \
	-Dudev=false -Dudevdir="$dir/inst/udev" -Dsystemdsystemunitdir=no -Dsystemd_suspend_resume=false \
	-Dsystemd_journal=false -Dpolkit=no -Dqmi=false -Dmbim=false -Dqrtr=false -Dintrospection=false -Dman=false \
	-Dbash_completion=false -Dexamples=false -Dtests=true ${MESON_OPTIONS:-} >"$dir/setup.log" 2>&1 \
	|| { tail -20 "$dir/setup.log"; exit 1; }
ninja -C "$dir/build" >"$dir/build.log" 2>&1 || { grep -A5 'error' "$dir/build.log" | head -40; exit 1; }
echo "$dir/build"
