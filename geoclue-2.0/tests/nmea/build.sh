#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Builds GeoClue with the patches of this recipe for the tests of the NMEA source (run.py), into a directory of its own. Nothing is
# installed, no package is built. Needs the build dependencies of geoclue-2.0.
# usage: build.sh <orig.tar.bz2> <new directory> [last patch number, default all]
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
${MESON:-meson} setup "$dir/build" "$dir/src" --prefix="$dir/inst" --sysconfdir="$dir/etc" -Dlibgeoclue=false \
	-Dintrospection=false -Dvapi=false -Dgtk-doc=false -Ddemo-agent=false -Dcompass=false -Dip-source=false \
	-Dsystemd-system-unit-dir="$dir/units" -Ddbus-sys-dir="$dir/dbus" >"$dir/setup.log" 2>&1 \
	|| { tail -20 "$dir/setup.log"; exit 1; }
ninja -C "$dir/build" >"$dir/build.log" 2>&1 || { grep -A5 'error' "$dir/build.log" | head -40; exit 1; }
grep -A3 'warning:' "$dir/build.log" | grep -A3 -E 'gclue-(location|locator)\.c' || true
