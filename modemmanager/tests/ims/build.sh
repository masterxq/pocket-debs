#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Builds ModemManager as ../calls/build.sh does, but with polkit and the resume handling of systemd, and the plugin of the
# simulated modem into <new directory>/build/ims-test/ (needs the headers of polkit-gobject-1 and libsystemd as well).
# usage: build.sh <orig.tar.xz> <new directory> [last patch number, default all]
set -eu
[ $# -ge 2 ] || { sed -n '5s/^# //p' "$0"; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
MESON_OPTIONS="-Dpolkit=permissive -Dsystemd_suspend_resume=true" "$here/../calls/build.sh" "$@" > /dev/null
build=$(cd "$2/build" && pwd); src=$(cd "$2/src" && pwd)
mkdir "$build/ims-test"
${CC:-cc} -shared -fPIC -g -O1 -Wall -Werror $(pkg-config --cflags gio-unix-2.0 gmodule-2.0) -include "$build/config.h" \
	-I"$build" -I"$src/include" -I"$build/include" -I"$src/libmm-glib" -I"$build/libmm-glib" -I"$build/libmm-glib/generated" \
	-I"$src/src" -I"$build/src" -I"$src/src/plugins" -I"$src/src/kerneldevice" -I"$src/libqcdm" -DMM_MODULE_NAME='"ims-test"' \
	-o "$build/ims-test/libmm-plugin-ims-test.so" "$here/mm-plugin-ims-test.c"
echo "$build"
