/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * What the modem has to know of Wi-Fi calling, so that it takes a registration
 * and calls over WLAN. See mm-ims-wlan-mtk-eccci.c.
 */

#ifndef MM_IMS_WLAN_MTK_ECCCI_H
#define MM_IMS_WLAN_MTK_ECCCI_H

#include "mm-broadband-modem-mtk-eccci.h"

/* data of the modem object: the operators for IMS its setting is known to have */
#define MM_IMS_OPERATORS_TAG "mtk-eccci-ims-operators"

typedef struct _MMImsWlanMtkEccci MMImsWlanMtkEccci;

typedef enum {
    MM_IMS_WLAN_MTK_ECCCI_OFF,     /* as without Wi-Fi calling */
    MM_IMS_WLAN_MTK_ECCCI_ALLOWED,
    MM_IMS_WLAN_MTK_ECCCI_BEHIND,  /* there is a WLAN, but LTE is better */
    MM_IMS_WLAN_MTK_ECCCI_FRONT,   /* WLAN is better */
} MMImsWlanMtkEccciState;

/* done: the state last asked for is reached. Never from within set(). */
MMImsWlanMtkEccci      *mm_ims_wlan_mtk_eccci_new  (MMBroadbandModemMtkEccci *modem,
                                                    void                   (* done) (gpointer user_data),
                                                    gpointer                  user_data);
void                    mm_ims_wlan_mtk_eccci_free (MMImsWlanMtkEccci        *self);

/* TRUE: it is in this state already */
gboolean                mm_ims_wlan_mtk_eccci_set  (MMImsWlanMtkEccci        *self,
                                                    MMImsWlanMtkEccciState    state);
gboolean                mm_ims_wlan_mtk_eccci_is   (MMImsWlanMtkEccci        *self,
                                                    MMImsWlanMtkEccciState    state);

/* AT command that switches IMS on in the modem, with Wi-Fi calling as it is now for this modem object */
const gchar            *mm_ims_wlan_mtk_eccci_switch (MMBroadbandModemMtkEccci *modem);

#endif /* MM_IMS_WLAN_MTK_ECCCI_H */
