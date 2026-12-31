/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Tells the modem which WLAN there is and how good it is (QMI service DSD) */
#ifndef WLAN_DSD_H
#define WLAN_DSD_H

#include "network.h"

typedef struct dsd Dsd;

Dsd *dsd_new(guint32 node, guint32 port, Network *network);
void dsd_free(Dsd *dsd);
/* A WLAN without a device: there is none (any more) */
void dsd_set_wlan(Dsd *dsd, const WlanInfo *info);

#endif
