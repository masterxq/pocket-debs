/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The WLAN the phone is connected to, as NetworkManager and wpa_supplicant know it */
#ifndef WLAN_NETWORK_H
#define WLAN_NETWORK_H

#include <glib.h>
#include <net/if.h>

#include "netlink.h"

typedef struct {
	int ifindex;		/* 0: no WLAN, the rest is not set then */
	char name[IFNAMSIZ];
	guint8 bssid[6];
	guint8 ssid[32];
	guint ssid_length;
	guint32 frequency;	/* MHz */
	Address ipv4, ipv6;
	Address dns4[2], dns6[2];
	gboolean internet;	/* no sign that there is none */
	gboolean preferred;	/* the default route is there */
} WlanInfo;

typedef void (*NetworkChanged)(const WlanInfo *info, gpointer data);
typedef void (*NetworkSignal)(int rssi, gpointer data);

typedef struct network Network;

/* The function is called with the first state and then with each change. */
Network *network_new(NetworkChanged changed, gpointer data);
void network_free(Network *network);

/* Asks for the level in dBm. No answer without a WLAN, or after network_free(). */
void network_poll_signal(Network *network, NetworkSignal signal, gpointer data);
/* Nobody waits for it any more */
void network_forget_signal(Network *network);

#endif
