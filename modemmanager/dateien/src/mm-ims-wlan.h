/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Voice over IMS: whether there is a WLAN with a way out, and how well it is received.
 */

#ifndef MM_IMS_WLAN_H
#define MM_IMS_WLAN_H

#include <glib.h>

typedef struct _MMImsWlan MMImsWlan;

/* changed: also without a change, after each look at the level. It must not free the object. */
MMImsWlan *mm_ims_wlan_new     (gpointer         log_object,
                                void          (* changed) (gpointer user_data),
                                gpointer         user_data);
void       mm_ims_wlan_free    (MMImsWlan       *self);

gboolean   mm_ims_wlan_is_there (MMImsWlan      *self);
/* RSSI in dBm, 0: not known */
gint       mm_ims_wlan_get_rssi (MMImsWlan      *self);

#endif /* MM_IMS_WLAN_H */
