/* SPDX-License-Identifier: GPL-2.0-or-later */
/* What path.bpf.c and the maps in it use. */
#ifndef WLAN_PATH_BPF_H
#define WLAN_PATH_BPF_H

/* A port, or the identifier of an ICMP echo, the modem has sent something from. In network byte order. */
struct flow_key {
	__u16 port;
	__u8 protocol;
	__u8 version;
};

struct fragment_key {
	__u32 source[4];
	__u32 id;
};

#endif
