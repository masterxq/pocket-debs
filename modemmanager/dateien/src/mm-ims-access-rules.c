/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "mm-ims-access-rules.h"

/* Providers with another preference than the default of Android, WLAN */
static const struct {
    const gchar     *mcc;
    const gchar     *mnc;
    MMImsPreference  home;
    MMImsPreference  roaming;
} providers[] = {
    { "262", "01", MM_IMS_PREFER_IMS,  MM_IMS_PREFER_IMS },
    { "262", "02", MM_IMS_PREFER_WLAN, MM_IMS_PREFER_CELLULAR },
    { "262", "06", MM_IMS_PREFER_IMS,  MM_IMS_PREFER_IMS },
    { "262", "98", MM_IMS_PREFER_IMS,  MM_IMS_PREFER_IMS },
};

MMImsPreference
mm_ims_access_rules_preference (const gchar *mcc,
                                const gchar *mnc,
                                gboolean     roaming)
{
    guint i;

    for (i = 0; i < G_N_ELEMENTS (providers); i++)
        if (g_strcmp0 (providers[i].mcc, mcc) == 0 && g_strcmp0 (providers[i].mnc, mnc) == 0)
            return roaming ? providers[i].roaming : providers[i].home;
    return MM_IMS_PREFER_WLAN;
}

/* Two levels, so that a value between them changes nothing */
static gboolean
good_enough (gint     level,
             gboolean in_use,
             gint     poor,
             gint     fair)
{
    return !level || level >= (in_use ? poor : fair);
}

MMImsAccess
mm_ims_access_rules_choose (const MMImsSituation *now)
{
    gboolean on_wlan = now->access == MM_IMS_ACCESS_WLAN;
    gboolean wlan;
    gboolean lte;

    if (!now->wlan)
        return MM_IMS_ACCESS_LTE;
    /* a weak one is better than nothing */
    if (now->cell == MM_IMS_CELL_NONE)
        return MM_IMS_ACCESS_WLAN;

    wlan = good_enough (now->wlan_rssi, on_wlan, MM_IMS_WLAN_POOR, MM_IMS_WLAN_FAIR);
    lte = now->cell == MM_IMS_CELL_IMS && good_enough (now->lte_rsrp, !on_wlan, MM_IMS_LTE_POOR, MM_IMS_LTE_FAIR);
    if (!wlan)
        return MM_IMS_ACCESS_LTE;
    switch (now->preference) {
    case MM_IMS_PREFER_IMS:
        return lte ? MM_IMS_ACCESS_LTE : MM_IMS_ACCESS_WLAN;
    case MM_IMS_PREFER_CELLULAR:
        /* circuit switched calls are as good, only LTE at its edge is not */
        return (lte || now->cell == MM_IMS_CELL_VOICE) ? MM_IMS_ACCESS_LTE : MM_IMS_ACCESS_WLAN;
    case MM_IMS_PREFER_WLAN:
    default:
        return MM_IMS_ACCESS_WLAN;
    }
}
