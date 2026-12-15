/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Based on mm-plugin-mtk-ccci from plinius-mainline (GPL-2.0-or-later).
 * Copyright (C) 2026 Jan Benedikt <karagos01@gmail.com>
 * Copyright (C) 2026 lisbon port
 */

#ifndef MM_BROADBAND_MODEM_MTK_ECCCI_H
#define MM_BROADBAND_MODEM_MTK_ECCCI_H

#include "mm-broadband-modem.h"
#include "mm-port-serial-at.h"

#define MM_TYPE_BROADBAND_MODEM_MTK_ECCCI            (mm_broadband_modem_mtk_eccci_get_type ())
#define MM_BROADBAND_MODEM_MTK_ECCCI(obj)            (G_TYPE_CHECK_INSTANCE_CAST ((obj), MM_TYPE_BROADBAND_MODEM_MTK_ECCCI, MMBroadbandModemMtkEccci))
#define MM_BROADBAND_MODEM_MTK_ECCCI_CLASS(klass)    (G_TYPE_CHECK_CLASS_CAST ((klass),  MM_TYPE_BROADBAND_MODEM_MTK_ECCCI, MMBroadbandModemMtkEccciClass))
#define MM_IS_BROADBAND_MODEM_MTK_ECCCI(obj)         (G_TYPE_CHECK_INSTANCE_TYPE ((obj), MM_TYPE_BROADBAND_MODEM_MTK_ECCCI))
#define MM_IS_BROADBAND_MODEM_MTK_ECCCI_CLASS(klass) (G_TYPE_CHECK_CLASS_TYPE ((klass),  MM_TYPE_BROADBAND_MODEM_MTK_ECCCI))
#define MM_BROADBAND_MODEM_MTK_ECCCI_GET_CLASS(obj)  (G_TYPE_INSTANCE_GET_CLASS ((obj),  MM_TYPE_BROADBAND_MODEM_MTK_ECCCI, MMBroadbandModemMtkEccciClass))

typedef struct _MMBroadbandModemMtkEccci MMBroadbandModemMtkEccci;
typedef struct _MMBroadbandModemMtkEccciClass MMBroadbandModemMtkEccciClass;
typedef struct _MMBroadbandModemMtkEccciPrivate MMBroadbandModemMtkEccciPrivate;

struct _MMBroadbandModemMtkEccci {
    MMBroadbandModem                 parent;
    MMBroadbandModemMtkEccciPrivate *priv;
};

struct _MMBroadbandModemMtkEccciClass {
    MMBroadbandModemClass parent;
};

GType mm_broadband_modem_mtk_eccci_get_type (void);

MMBroadbandModemMtkEccci *mm_broadband_modem_mtk_eccci_new (const gchar  *device,
                                                            const gchar  *physdev,
                                                            const gchar **drivers,
                                                            const gchar  *plugin,
                                                            guint16       vendor_id,
                                                            guint16       product_id);

/* "+CGEV: ME PDN ACT <aid>" capture for the bearer: the generic +CGEV
 * handler of MMBroadbandModem would otherwise remove the line from the
 * AT+EAPNACT response. watch() installs the handler (idempotent) and clears
 * the last value, take() returns the last <aid> seen (-1: none) and clears it. */
/* dual SIM: slot of the phone SIM (/etc/lisbon/modem-sim, telefonkarte) */
guint mm_broadband_modem_mtk_eccci_phone_sim (void);
/* dual SIM: slot of the data SIM (datenkarte, by default the other SIM) */
guint mm_broadband_modem_mtk_eccci_data_sim (void);

/* dual SIM, modem object of the data SIM: network command channel (AT+EIF), NULL: none (single SIM,
 * other SIM, channel missing); whether +EIF reports come on a network channel */
MMPortSerialAt *mm_broadband_modem_mtk_eccci_peek_nw_cmd_port (MMBroadbandModemMtkEccci *self);
gboolean        mm_broadband_modem_mtk_eccci_has_nw_urc_port  (MMBroadbandModemMtkEccci *self);

void mm_broadband_modem_mtk_eccci_pdn_act_watch (MMBroadbandModemMtkEccci *self,
                                                 MMPortSerialAt           *port);
gint mm_broadband_modem_mtk_eccci_pdn_act_take  (MMBroadbandModemMtkEccci *self);

/* PDNs left active by a previous ModemManager: this object took the modem
 * with the radio on (a call was running, no flight mode at initialization).
 * AT+EAPNACT=1 fails with +CME ERROR: 5847 for an APN the AT side still
 * uses, until that PDN is released. Reset by the release or by a successful
 * activation. */
gboolean mm_broadband_modem_mtk_eccci_get_pdn_inherited (MMBroadbandModemMtkEccci *self);
void     mm_broadband_modem_mtk_eccci_set_pdn_inherited (MMBroadbandModemMtkEccci *self,
                                                         gboolean                  inherited);

/* Last "+EIF: <id>, ifup, <type>" (and its MTU) not yet taken and not
 * brought down again, also from before the AT+EAPNACT. FALSE: none. */
gboolean mm_broadband_modem_mtk_eccci_eif_take (MMBroadbandModemMtkEccci *self,
                                                gint                     *id,
                                                guint                    *type,
                                                guint                    *mtu);

/* Attach APN ("<apn>", protocol "IP", "IPV6" or "IPV4V6"): the one the modem
 * was set up with at power-up, else the one for the SIM (stored per SIM, else
 * /etc/lisbon/modem-apn, default "internet" "IP"). Returns TRUE when the
 * modem's APN table holds it as loaded at power-up (no further table write
 * needed). */
gboolean mm_broadband_modem_mtk_eccci_get_attach_apn (MMBroadbandModemMtkEccci  *self,
                                                      const gchar              **apn,
                                                      const gchar              **protocol);

/* APN table (AT+EAPNSET) besides the attach APN: key of the additional entry
 * the table holds, NULL when it holds only the attach APN. */
const gchar *mm_broadband_modem_mtk_eccci_get_table_extra (MMBroadbandModemMtkEccci *self);
void         mm_broadband_modem_mtk_eccci_set_table_extra (MMBroadbandModemMtkEccci *self,
                                                           const gchar              *key);

/* AT commands (without "AT") that load the APN table with the attach APN
 * entry and, when apn is not NULL, one more entry for that APN. The attach
 * APN entry stays the same, so the attach PDN is not touched. */
GPtrArray *mm_broadband_modem_mtk_eccci_apn_table_commands (MMBroadbandModemMtkEccci *self,
                                                            const gchar              *apn,
                                                            const gchar              *protocol,
                                                            const gchar              *user,
                                                            const gchar              *password,
                                                            guint                     authtype);

#endif /* MM_BROADBAND_MODEM_MTK_ECCCI_H */
