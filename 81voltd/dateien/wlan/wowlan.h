/* SPDX-License-Identifier: GPL-2.0-or-later */
/* What wakes the phone over the WLAN while it sleeps. A WLAN chip that does not wake at any packet needs to be told which. */
#ifndef WLAN_WOWLAN_H
#define WLAN_WOWLAN_H

#include "netlink.h"

/* ESP from the other end of a tunnel; in UDP with a source port, else 0. Also who asks for the address of the phone in it. */
typedef struct {
	Address source;
	Address destination;
	guint16 source_port;
} WakeSource;

/* Replaces the sources of an earlier call and leaves what others have set. A lost WLAN wakes too while there is a source. */
void wowlan_set_sources(int ifindex, const WakeSource *sources, guint n);

#endif
