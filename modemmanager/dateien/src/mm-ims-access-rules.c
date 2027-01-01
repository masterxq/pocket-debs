/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */

#include <string.h>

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

/*****************************************************************************/

/* Our own values, only HOLD_ALONE is one of Android: the least time between two moves in the modem */
#define HOLD_ALONE 10000
#define FORGET     600000 /* one loss for each such time without another one */
#define HOUR       3600000

static const guint holds[] = { 0, 0, 30000, 60000, 120000, 240000, 480000, 600000 };

static void
forget (MMImsBrake *self,
        gint64      now)
{
    gint64 n = (now - self->last) / FORGET;

    if (n <= 0)
        return;
    self->losses = (n >= self->losses) ? 0 : self->losses - (guint) n;
    self->last += n * FORGET;
}

void
mm_ims_brake_lost (MMImsBrake *self,
                   gint64      now)
{
    forget (self, now);
    self->losses = MIN (self->losses + 1, G_N_ELEMENTS (holds) - 1);
    self->last = now;
}

void
mm_ims_brake_away (MMImsBrake *self,
                   gint64      now)
{
    forget (self, now);
    self->last = now;
}

void
mm_ims_brake_setup (MMImsBrake *self,
                    gint64      now)
{
    memmove (&self->setups[1], &self->setups[0], (G_N_ELEMENTS (self->setups) - 1) * sizeof (self->setups[0]));
    self->setups[0] = now;
    self->n_setups = MIN (self->n_setups + 1, G_N_ELEMENTS (self->setups));
}

guint
mm_ims_brake_hold (MMImsBrake *self,
                   gint64      now,
                   gboolean    alone)
{
    forget (self, now);
    return alone ? MIN (holds[self->losses], HOLD_ALONE) : holds[self->losses];
}

gint64
mm_ims_brake_full (MMImsBrake *self,
                   gint64      now,
                   gboolean    alone)
{
    guint  most = alone ? MM_IMS_BRAKE_SETUPS_ALONE : MM_IMS_BRAKE_SETUPS;
    gint64 until;

    if (self->n_setups < most)
        return 0;
    until = self->setups[most - 1] + HOUR;
    return until > now ? until : 0;
}
