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
# Two SIMs (../bearers/ims.py): ports named ...-slot<n>-1 and -2 are the command and the URC channel, ...-nw-1 and -2 the
# network channels, as the udev rules mark them. SIGUSR2 asks every modem object for its IMS registration.
grep -q '        /\* The plugin may specify NONE_NO_GENERIC' "$dir/src/src/mm-base-modem.c"
sed -i 's|^        /\* The plugin may specify NONE_NO_GENERIC|        if (strstr (name, "-slot"))\n            at_pflags = g_str_has_suffix (name, "-1") ? MM_PORT_SERIAL_AT_FLAG_PRIMARY : MM_PORT_SERIAL_AT_FLAG_SECONDARY;\n&|' \
	"$dir/src/src/mm-base-modem.c"
plugin=$dir/src/src/plugins/mtk-eccci/mm-broadband-modem-mtk-eccci.c
if grep -q 'modem_objects = g_list_append (modem_objects, self);' "$plugin"; then
	sed -i -e 's|MM_PORT_SUBSYS_TTY, MM_PORT_TYPE_AT);|MM_PORT_SUBSYS_UNKNOWN, MM_PORT_TYPE_AT);|' \
		-e 's|^\(  *\)if (v \&\& g_str_equal (v, kind))|\1if (strstr (mm_port_get_device (l->data), "-nw-"))\n\1    v = g_str_has_suffix (mm_port_get_device (l->data), "-1") ? "urc" : "cmd";\n&|' \
		-e 's|^    modem_objects = g_list_append (modem_objects, self);|&\n    test_ims_registration ();|' \
		-e 's|^static GList \*modem_objects;.*|&\nstatic void test_ims_registration (void);|' "$plugin"
	grep -q '"-nw-"' "$plugin"
	cat "$recipe/tests/bearers/ims-registration.c" >> "$plugin"
fi
# The AT channel of the SIM card (../channel/run.py): a port named ...-card.
if [ -e "$dir/src/src/plugins/mtk-eccci/mm-ims-mtk-eccci.c" ]; then
	sed -i 's|if (kernel_device && mm_kernel_device_get_property_as_boolean (kernel_device, "ID_MM_MTK_ECCCI_CARD"))|if (g_str_has_suffix (mm_port_get_device (MM_PORT (l->data)), "-card") \|\| (kernel_device \&\& FALSE))|' "$plugin"
	grep -q '"-card"' "$plugin"
fi
${MESON:-meson} setup "$dir/build" "$dir/src" --prefix="$dir/inst" --auto-features=disabled \
	-Dudev=false -Dudevdir="$dir/inst/udev" -Dsystemdsystemunitdir=no -Dsystemd_suspend_resume=false \
	-Dsystemd_journal=false -Dpolkit=no -Dqmi=false -Dmbim=false -Dqrtr=false -Dintrospection=false -Dman=false \
	-Dbash_completion=false -Dexamples=false -Dtests=true ${MESON_OPTIONS:-} >"$dir/setup.log" 2>&1 \
	|| { tail -20 "$dir/setup.log"; exit 1; }
ninja -C "$dir/build" >"$dir/build.log" 2>&1 || { grep -A5 'error' "$dir/build.log" | head -40; exit 1; }
echo "$dir/build"
