/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The network connections the modem has over the WLAN.
 *
 * For mobile data the phone asks the modem for a connection and uses it. Here
 * it is the other way round: the modem brings up connections, on multiplexed
 * channels that are marked as reversed, and the phone gets their packets to
 * the WLAN. There are two kinds: directly with the addresses of the phone (DNS
 * and IKE of the modem) and through the ESP tunnel to the operator, whose keys
 * the modem has negotiated.
 */
#ifndef WLAN_CHANNELS_H
#define WLAN_CHANNELS_H

#include "network.h"
#include "qmi.h"

typedef struct channels Channels;

/* ready is called when the modem can use the channels, also again after they had to be set up anew */
typedef void (*ChannelsReady)(gpointer data);

Channels *channels_new(guint32 node, QmiServices *services, ChannelsReady ready, gpointer data);
void channels_free(Channels *channels);
void channels_set_wlan(Channels *channels, const WlanInfo *info);

/* Removes what an earlier run may have left in the kernel */
void channels_clean_up(void);

#endif
