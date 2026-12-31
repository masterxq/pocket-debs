/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Calls over IMS as calls of ModemManager. See mm-ims-calls-mtk-eccci.c.
 */

#ifndef MM_IMS_CALLS_MTK_ECCCI_H
#define MM_IMS_CALLS_MTK_ECCCI_H

#include <gio/gio.h>

#include "mm-base-call.h"
#include "mm-broadband-modem-mtk-eccci.h"
#include "mm-ims-channel-mtk-eccci.h"

typedef struct _MMImsCallsMtkEccci MMImsCallsMtkEccci;

typedef struct {
    gboolean (* can_dial)     (gpointer user_data); /* registered, with service, and wanted */
    gboolean (* wanted)       (gpointer user_data);
    gboolean (* others_busy)  (gpointer user_data); /* the other SIM has a call */
    void     (* needs_sound)  (gpointer user_data); /* a call the modem has a part in goes on to its sound */
    void     (* sound_over)   (gpointer user_data); /* there is no such call any more */
} MMImsCallsMtkEccciEvents;

/* One per modem object with IMS, found by the functions below that take the modem object; without one those do nothing
 * and return FALSE */
MMImsCallsMtkEccci *mm_ims_calls_mtk_eccci_new  (MMBroadbandModemMtkEccci        *modem,
                                                 MMImsChannelMtkEccci            *channel,
                                                 const MMImsCallsMtkEccciEvents  *events,
                                                 gpointer                         user_data);
void                mm_ims_calls_mtk_eccci_free (MMImsCallsMtkEccci              *self);

/* A word of the service about a call */
void mm_ims_calls_mtk_eccci_word (MMImsCallsMtkEccci             *self,
                                  const MMImsChannelMtkEccciCall *word);
/* The service is through with a switch or with tones */
void mm_ims_calls_mtk_eccci_done (MMImsCallsMtkEccci *self,
                                  guint64             id,
                                  gboolean            ok);
/* The service, its generation or the bearer is gone */
void mm_ims_calls_mtk_eccci_lost (MMImsCallsMtkEccci *self);

/* What a client wants of a call. FALSE: a circuit switched call, nothing was done. */
gboolean mm_ims_calls_mtk_eccci_start  (MMBroadbandModemMtkEccci *modem,
                                        MMBaseCall               *call,
                                        GAsyncReadyCallback       callback,
                                        gpointer                  user_data);
gboolean mm_ims_calls_mtk_eccci_accept (MMBroadbandModemMtkEccci *modem,
                                        MMBaseCall               *call,
                                        GAsyncReadyCallback       callback,
                                        gpointer                  user_data);
gboolean mm_ims_calls_mtk_eccci_hangup (MMBroadbandModemMtkEccci *modem,
                                        MMBaseCall               *call,
                                        GAsyncReadyCallback       callback,
                                        gpointer                  user_data);
gboolean mm_ims_calls_mtk_eccci_dtmf   (MMBroadbandModemMtkEccci *modem,
                                        MMBaseCall               *call,
                                        const gchar              *digits,
                                        GAsyncReadyCallback       callback,
                                        gpointer                  user_data);
/* The commands of the Voice interface: hold the active call, or end it, and go on with the other one. FALSE: there is
 * no call over IMS. */
gboolean mm_ims_calls_mtk_eccci_switch (MMBroadbandModemMtkEccci *modem,
                                        gboolean                  hangup,
                                        GAsyncReadyCallback       callback,
                                        gpointer                  user_data);
/* Hangs up all of them that only the service has, and does not wait */
void     mm_ims_calls_mtk_eccci_hangup_all (MMBroadbandModemMtkEccci *modem);
/* Hangs up the one the modem has a part in. FALSE: there is none. */
gboolean mm_ims_calls_mtk_eccci_hangup_leg (MMBroadbandModemMtkEccci *modem,
                                            GAsyncReadyCallback       callback,
                                            gpointer                  user_data);

/* The modem knows nothing of this call; call NULL: whether there is such a call */
gboolean mm_ims_calls_mtk_eccci_only_ims (MMBroadbandModemMtkEccci *modem,
                                          MMBaseCall               *call);
/* The states of this call come from the service, not from the modem */
gboolean mm_ims_calls_mtk_eccci_follows_service (MMBroadbandModemMtkEccci *modem,
                                                 MMBaseCall               *call);

/* What the modem says of calls */
/* An id of a call that is over, but not yet for the modem */
gboolean mm_ims_calls_mtk_eccci_is_over       (MMBroadbandModemMtkEccci *modem,
                                               guint                     id);
/* +EAIC; over_ims: the modem says so; TRUE: refuse it */
gboolean mm_ims_calls_mtk_eccci_announced     (MMBroadbandModemMtkEccci *modem,
                                               guint                     id,
                                               const gchar              *number,
                                               gboolean                  over_ims);
/* +ECPI; reason: of an end; TRUE: nothing for the call list */
gboolean mm_ims_calls_mtk_eccci_progress      (MMBroadbandModemMtkEccci *modem,
                                               guint                     id,
                                               guint                     type,
                                               gboolean                  incoming,
                                               const gchar              *number,
                                               MMCallStateReason         reason);
/* The call was put into the call list */
void     mm_ims_calls_mtk_eccci_reported      (MMBroadbandModemMtkEccci *modem);
/* The modem has a part in a call, and refuses +CLCC for as long */
gboolean mm_ims_calls_mtk_eccci_has_leg       (MMBroadbandModemMtkEccci *modem);
/* A call waits to be dialed once more: +CLCC says nothing about it now */
gboolean mm_ims_calls_mtk_eccci_redials       (MMBroadbandModemMtkEccci *modem);
/* +CLCC, before the calls are compared with it: a list of MMCallInfo */
GList   *mm_ims_calls_mtk_eccci_complete_list (MMBroadbandModemMtkEccci *modem,
                                               GList                    *list);
/* +CEN1 (number NULL) and +CEN2, the emergency numbers of the network */
void     mm_ims_calls_mtk_eccci_network_emergency (MMBroadbandModemMtkEccci *modem,
                                                   const gchar              *number);

#endif /* MM_IMS_CALLS_MTK_ECCCI_H */
