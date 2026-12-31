/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The SIM card answers a challenge of the network, for the registration at
 * IMS. Everything about how this modem does it is behind this interface.
 */

#ifndef MM_IMS_CARD_MTK_ECCCI_H
#define MM_IMS_CARD_MTK_ECCCI_H

#include <gio/gio.h>

#include "mm-modem-helpers-mtk-eccci.h"
#include "mm-port-serial-at.h"

/* The longest time until authenticate() has an answer */
#define MM_IMS_CARD_MTK_ECCCI_TIMEOUT 10 /* seconds */

#define MM_TYPE_IMS_CARD_MTK_ECCCI mm_ims_card_mtk_eccci_get_type ()
G_DECLARE_FINAL_TYPE (MMImsCardMtkEccci, mm_ims_card_mtk_eccci, MM, IMS_CARD_MTK_ECCCI, GObject)

/* port: a channel to the SIM that nothing else uses. It is opened here, without sending anything. */
MMImsCardMtkEccci *mm_ims_card_mtk_eccci_new (MMPortSerialAt  *port,
                                              GError         **error);

/* Whether the card can be asked on this channel. For after a missing answer too: a channel that is still busy with it
 * refuses this. */
void     mm_ims_card_mtk_eccci_check        (MMImsCardMtkEccci    *self,
                                             GAsyncReadyCallback   callback,
                                             gpointer              user_data);
gboolean mm_ims_card_mtk_eccci_check_finish (MMImsCardMtkEccci    *self,
                                             GAsyncResult         *res,
                                             GError              **error);

/* rand, autn: 32 hex digits each. One at a time, a second one gets MM_MTK_ECCCI_AKA_BUSY. */
void mm_ims_card_mtk_eccci_authenticate        (MMImsCardMtkEccci   *self,
                                                const gchar         *rand,
                                                const gchar         *autn,
                                                GAsyncReadyCallback  callback,
                                                gpointer             user_data);
/* The caller clears aka after use */
void mm_ims_card_mtk_eccci_authenticate_finish (MMImsCardMtkEccci   *self,
                                                GAsyncResult        *res,
                                                MMMtkEccciAka       *aka);

#endif /* MM_IMS_CARD_MTK_ECCCI_H */
