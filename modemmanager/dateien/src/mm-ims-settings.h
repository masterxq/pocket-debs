/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Voice over IMS: what the phone model offers, and the wish stored for a SIM card.
 */

#ifndef MM_IMS_SETTINGS_H
#define MM_IMS_SETTINGS_H

#include <glib.h>

typedef enum { /*< skip >*/
    MM_IMS_ACCESS_LTE,  /* VoLTE */
    MM_IMS_ACCESS_WLAN, /* Wi-Fi calling (VoWiFi) */
} MMImsAccess;

#define MM_IMS_ACCESS_N 2

/* All functions take the directory that holds the files below, NULL for "/" (tests use another one). */

/* Settings of the phone model: the device package has the first file, the owner of the phone may have the second one,
 * which is read afterwards. Lines KEY=yes or KEY=no in shell syntax; anything else means no. */
#define MM_IMS_MODEL_FILE       "/usr/share/tuxling/default/tuxling-ims"
#define MM_IMS_MODEL_FILE_OWNER "/etc/default/tuxling-ims"

void mm_ims_settings_load_model (const gchar *root,
                                 gboolean     offered[MM_IMS_ACCESS_N],
                                 gpointer     log_object);

/* Wish for each SIM card. The identifier of a card (ICCID) is only used as HMAC with a random key of this file: it has
 * so few free digits that a plain hash could be reversed by trying them. */
#define MM_IMS_STORE_FILE "/var/lib/ModemManager/ims"

/* A card without an entry has no wish. Fails only if there is a file that cannot be read. */
gboolean mm_ims_settings_load_desired (const gchar  *root,
                                       const gchar  *iccid,
                                       gboolean      desired[MM_IMS_ACCESS_N],
                                       gpointer      log_object,
                                       GError      **error);

gboolean mm_ims_settings_store_desired (const gchar  *root,
                                        const gchar  *iccid,
                                        MMImsAccess   access,
                                        gboolean      desired,
                                        gpointer      log_object,
                                        GError      **error);

#endif /* MM_IMS_SETTINGS_H */
