/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Voice over IMS: which access is better, for a registration that can be made over LTE and over WLAN.
 */

#ifndef MM_IMS_ACCESS_RULES_H
#define MM_IMS_ACCESS_RULES_H

#include <glib.h>

#include "mm-ims-settings.h"

/* What the provider prefers, as it is known from Android */
typedef enum { /*< skip >*/
    MM_IMS_PREFER_WLAN,     /* WLAN whenever it is good enough */
    MM_IMS_PREFER_IMS,      /* LTE where it has IMS, WLAN rather than circuit switched calls */
    MM_IMS_PREFER_CELLULAR, /* WLAN only where there are no calls over the mobile network */
} MMImsPreference;

/* What calls the mobile network has now */
typedef enum { /*< skip >*/
    MM_IMS_CELL_NONE,
    MM_IMS_CELL_VOICE, /* circuit switched */
    MM_IMS_CELL_IMS,   /* registration at IMS over LTE possible as well */
} MMImsCell;

/* Levels in dBm, 0: not known, taken as good */
#define MM_IMS_WLAN_POOR -85 /* RSSI: below that WLAN is left */
#define MM_IMS_WLAN_FAIR -75 /* from there it is taken */
#define MM_IMS_LTE_POOR  -116 /* RSRP, the same */
#define MM_IMS_LTE_FAIR  -106

typedef struct {
    MMImsPreference preference;
    MMImsAccess     access;      /* the present one */
    gboolean        wlan;        /* there is one with a way out */
    gint            wlan_rssi;
    MMImsCell       cell;
    gint            lte_rsrp;
} MMImsSituation;

MMImsPreference mm_ims_access_rules_preference (const gchar          *mcc,
                                                const gchar          *mnc,
                                                gboolean              roaming);
MMImsAccess     mm_ims_access_rules_choose     (const MMImsSituation *now);

#endif /* MM_IMS_ACCESS_RULES_H */
