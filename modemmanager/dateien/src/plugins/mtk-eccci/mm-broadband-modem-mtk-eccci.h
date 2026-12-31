/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Based on mm-plugin-mtk-ccci from plinius-mainline (GPL-2.0-or-later).
 * Copyright (C) 2026 Jan Benedikt <karagos01@gmail.com>
 * Copyright (C) 2026 lisbon port
 */

#ifndef MM_BROADBAND_MODEM_MTK_ECCCI_H
#define MM_BROADBAND_MODEM_MTK_ECCCI_H

#include "mm-bearer-list.h"
#include "mm-broadband-modem.h"
#include "mm-modem-helpers-mtk-eccci.h"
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

/* dual SIM: network command channel (AT+EIF) of the modem object of the data SIM, NULL: none (single SIM,
 * channel missing); whether +EIF reports come on a network channel */
MMPortSerialAt *mm_broadband_modem_mtk_eccci_peek_nw_cmd_port (MMBroadbandModemMtkEccci *self);
gboolean        mm_broadband_modem_mtk_eccci_has_nw_urc_port  (MMBroadbandModemMtkEccci *self);

void mm_broadband_modem_mtk_eccci_pdn_act_watch (MMBroadbandModemMtkEccci *self,
                                                 MMPortSerialAt           *port);
gint mm_broadband_modem_mtk_eccci_pdn_act_take  (MMBroadbandModemMtkEccci *self);

/* PDNs left active by a previous ModemManager: this object took the modem
 * with the radio on (a call was running, no flight mode at initialization).
 * AT+EAPNACT=1 fails with +CME ERROR: 5847 for an APN the AT side still
 * uses, until that PDN is released. Kept separately for IMS and all others,
 * each reset by the release or by a successful activation. */
gboolean mm_broadband_modem_mtk_eccci_get_pdn_inherited (MMBroadbandModemMtkEccci *self,
                                                         gboolean                  ims);
void     mm_broadband_modem_mtk_eccci_set_pdn_inherited (MMBroadbandModemMtkEccci *self,
                                                         gboolean                  ims,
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

/* A PDN that is being set up: from right before each AT+EAPNACT=1, which is
 * given to the queue next, until its interface is known, or it is released. */
typedef struct _MMMtkEccciActivation MMMtkEccciActivation;

MMMtkEccciActivation *mm_broadband_modem_mtk_eccci_activation_new  (MMBroadbandModemMtkEccci *self,
                                                                    gboolean                  ims);
/* the reply to AT+EAPNACT=1 is there, or there will be none */
void                  mm_broadband_modem_mtk_eccci_activation_answered (MMMtkEccciActivation *activation);
void                  mm_broadband_modem_mtk_eccci_activation_free (MMMtkEccciActivation     *activation);

typedef enum {
    MM_MTK_ECCCI_EIF_TAKEN,
    MM_MTK_ECCCI_EIF_NONE,       /* not yet */
    MM_MTK_ECCCI_EIF_SHARED,     /* cannot be told from the one of another PDN */
    MM_MTK_ECCCI_EIF_INCOMPLETE, /* only with all addresses of the PDN */
} MMMtkEccciEif;

/* The interface report of a PDN with these addresses, from all reports of both
 * SIMs nobody has taken. complete: a family without address has none; last:
 * there will be no other try. */
MMMtkEccciEif mm_broadband_modem_mtk_eccci_eif_take_matching (MMMtkEccciActivation *activation,
                                                              const gchar          *v4,
                                                              const gchar          *v6,
                                                              gboolean              complete,
                                                              gboolean              last,
                                                              gint                 *id,
                                                              guint                *type,
                                                              guint                *mtu);
/* ... and the one for ccmni<netif>, if there is one */
void          mm_broadband_modem_mtk_eccci_eif_take_netif    (gint                  netif,
                                                              gint                 *id,
                                                              guint                *type,
                                                              guint                *mtu);

/* Entries of the modem's APN table (AT+EAPNSET) besides the attach APN: one
 * for the internet bearer and one for the IMS bearer. */
typedef struct {
    gchar *apn;
    gchar *credentials; /* the two commands, without "AT" */
    gchar *settings;
} MMMtkEccciApnEntry;

MMMtkEccciApnEntry *mm_broadband_modem_mtk_eccci_apn_entry_new  (gboolean            ims,
                                                                 const gchar        *apn,
                                                                 const gchar        *protocol,
                                                                 const gchar        *user,
                                                                 const gchar        *password,
                                                                 guint               authtype);
void                mm_broadband_modem_mtk_eccci_apn_entry_free (MMMtkEccciApnEntry *entry);

/* APN of the internet or the IMS entry in the table, NULL: none */
const gchar *mm_broadband_modem_mtk_eccci_get_table_apn (MMBroadbandModemMtkEccci *self,
                                                         gboolean                  ims);
/* That entry leaves the table with the next write */
void mm_broadband_modem_mtk_eccci_forget_table_apn (MMBroadbandModemMtkEccci *self,
                                                    gboolean                  ims);

/* AT commands (without "AT") that load the APN table with this entry (NULL:
 * the bearer uses the attach APN), the attach APN and the entry of the other
 * kind; those two stay the same, so their PDNs are not touched. NULL: the
 * table is right as it is. Otherwise the table belongs to the writer until
 * end_table_write(). */
GPtrArray *mm_broadband_modem_mtk_eccci_begin_table_write (MMBroadbandModemMtkEccci *self,
                                                           gpointer                  writer,
                                                           gboolean                  ims,
                                                           const MMMtkEccciApnEntry *entry);
gboolean   mm_broadband_modem_mtk_eccci_is_table_busy     (MMBroadbandModemMtkEccci *self);
void       mm_broadband_modem_mtk_eccci_end_table_write   (MMBroadbandModemMtkEccci *self,
                                                           gpointer                  writer,
                                                           gboolean                  ims,
                                                           const MMMtkEccciApnEntry *entry,
                                                           gboolean                  written);

/* An IMS bearer was connected since ModemManager started: PDNs are told
 * apart by APN and addresses instead of by order (see the bearer) */
void     mm_broadband_modem_mtk_eccci_set_ims_used (void);
gboolean mm_broadband_modem_mtk_eccci_get_ims_used (void);

/* A call has another way now: a call list that was asked for before is not valid. compare: ask for a new one */
void     mm_broadband_modem_mtk_eccci_calls_changed (MMBroadbandModemMtkEccci *self,
                                                     gboolean                  compare);

/* The bearers of this modem object, NULL: of all */
void mm_broadband_modem_mtk_eccci_foreach_bearer (MMBroadbandModemMtkEccci *only,
                                                  MMBearerListForeachFunc   func,
                                                  gpointer                  user_data);

/* Net port of that name, also at the modem object of the other SIM */
MMPort *mm_broadband_modem_mtk_eccci_peek_net_port (MMBroadbandModemMtkEccci *self,
                                                    const gchar              *name);

/* IMS registration of this SIM as the modem knows it (AT+CIREG?), read only.
 * Without a complete reply FALSE and both unknown. */
void     mm_broadband_modem_mtk_eccci_load_ims_registration        (MMBroadbandModemMtkEccci  *self,
                                                                    GAsyncReadyCallback        callback,
                                                                    gpointer                   user_data);
gboolean mm_broadband_modem_mtk_eccci_load_ims_registration_finish (MMBroadbandModemMtkEccci  *self,
                                                                    GAsyncResult              *res,
                                                                    MMMtkEccciIms             *registered,
                                                                    MMMtkEccciIms             *voice,
                                                                    GError                   **error);

#endif /* MM_BROADBAND_MODEM_MTK_ECCCI_H */
