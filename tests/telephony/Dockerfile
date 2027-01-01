# The environment of the telephony tests (run.py), one stage for each group of suites so that a run takes only what it needs.
ARG SUITE=forky
FROM debian:${SUITE} AS modem
ENV DEBIAN_FRONTEND=noninteractive
RUN sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/debian.sources && apt-get update \
    && apt-get build-dep -y --no-install-recommends modemmanager network-manager \
    && apt-get install -y --no-install-recommends build-essential ccache ninja-build meson pkgconf libsystemd-dev libasound2-dev libdbus-1-dev \
       python3-gi gir1.2-glib-2.0 python3-dbus dbus dbus-daemon iproute2 procps systemd \
    && { apt-get install -y --no-install-recommends systemd-networkd || true; }

FROM modem AS ims
RUN apt-get install -y --no-install-recommends clang-23 lld-23 llvm-23 libc++-23-dev libc++abi-23-dev libssl-dev libssl3t64 \
    ca-certificates openssl

# The programs as packages, those of Debian; run.py puts the packages of this repository over them.
FROM debian:${SUITE} AS phone
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
    plasma-dialer pipewire pipewire-pulse pipewire-bin wireplumber callaudiod libspa-0.2-bluetooth libspa-0.2-modules modemmanager network-manager \
    libqt6sql6-sqlite python3-gi gir1.2-glib-2.0 python3-dbus dbus dbus-daemon iproute2 procps pulseaudio-utils gcc libc6-dev pkgconf libpipewire-0.3-dev \
    systemd systemd-sysv dbus-user-session libpam-systemd udev polkitd

FROM debian:${SUITE} AS messages
ENV DEBIAN_FRONTEND=noninteractive
RUN sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/debian.sources && apt-get update \
    && apt-get build-dep -y --no-install-recommends spacebar \
    && apt-get install -y --no-install-recommends ccache ninja-build python3-gi gir1.2-glib-2.0 python3-dbus dbus dbus-daemon libqt6sql6-sqlite
