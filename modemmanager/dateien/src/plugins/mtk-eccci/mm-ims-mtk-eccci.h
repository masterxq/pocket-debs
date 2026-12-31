/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Registration at IMS for the SIM of a modem object: the bearer, its net
 * device, and the IMS service that registers on it. See
 * mm-ims-mtk-eccci.c.
 */

#ifndef MM_IMS_MTK_ECCCI_H
#define MM_IMS_MTK_ECCCI_H

#include "mm-broadband-modem-mtk-eccci.h"
#include "mm-iface-modem-ims.h"
#include "mm-port-serial-at.h"

void mm_ims_mtk_eccci_iface_init (MMIfaceModemImsInterface *iface);

/* With the ports of the modem object, once. card: the channel for the SIM card, NULL: none, then there is no IMS */
void mm_ims_mtk_eccci_setup   (MMBroadbandModemMtkEccci *modem,
                               guint                     slot,
                               MMPortSerialAt           *card);
void mm_ims_mtk_eccci_dispose (MMBroadbandModemMtkEccci *modem);

/* Before the bearers of the modem are disconnected: ends the registration while the bearer still carries, then releases
 * the bearer. Done at once if there is nothing to end; never fails. */
void mm_ims_mtk_eccci_stop        (MMBroadbandModemMtkEccci *modem,
                                   GAsyncReadyCallback       callback,
                                   gpointer                  user_data);
void mm_ims_mtk_eccci_stop_finish (MMBroadbandModemMtkEccci *modem,
                                   GAsyncResult             *res);

/* The SIM card was pulled out or replaced: nothing more for it, without waiting */
void mm_ims_mtk_eccci_card_gone (MMBroadbandModemMtkEccci *modem);

#endif /* MM_IMS_MTK_ECCCI_H */
