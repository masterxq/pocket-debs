/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Voice over IMS: help for a plugin whose modem neither chooses between LTE
 * and WLAN nor makes the tunnel to the operator over WLAN by itself.
 *
 * The object decides on which access the registration is to be, orders the
 * tunnel from a service of the phone (imsd-epdg) and publishes the state of
 * Wi-Fi calling. The plugin has the registration and the SIM card. Without
 * such an object nothing of this is there: then the plugin says everything
 * itself with the functions of mm-iface-modem-ims.h.
 */

#ifndef MM_IMS_ACCESS_H
#define MM_IMS_ACCESS_H

#include <glib.h>

#include "mm-iface-modem-ims.h"
#include "mm-ims-access-rules.h"

typedef struct _MMImsAccessControl MMImsAccessControl;

/* Valid while the tunnel is there, until the next call of move() */
typedef struct {
    const gchar *dev;
    const gchar *address; /* of the family of the P-CSCFs */
    const gchar *pcscf;   /* separated by commas, in the order of the network */
} MMImsTunnel;

typedef struct {
    /* The registration goes there; one that runs on the other access ends with it. Never during a call of this SIM,
     * unless "gone": then the tunnel is not there any more. The plugin answers with moved() or failed(), also later.
     *   WLAN: the tunnel is up, and stays until moved(LTE)
     *   LTE:  also if there is no registration over LTE now; moved() then at once. It can come once more with "gone",
     *         when the tunnel goes before the registration has left it */
    void (* move)      (MMImsAccess        access,
                        const MMImsTunnel *tunnel, /* NULL for LTE */
                        gboolean           gone,
                        gpointer           user_data);
    /* While the registration is on WLAN: the WLAN is away for a moment, or back */
    void (* carries)   (gboolean           carries,
                        gpointer           user_data);
    /* The SIM card is to answer a challenge, with mm_ims_access_control_answer(). One at a time. */
    void (* challenge) (guint64            id,
                        const gchar       *rand,
                        const gchar       *autn,
                        gpointer           user_data);
    /* The level of LTE matters now, to be given with set_cell() */
    void (* measure)   (gpointer           user_data);
} MMImsAccessEvents;

/* Whether the tunnel service is installed */
gboolean            mm_ims_access_control_available (void);

/* modem: not a reference. Events come only from the main loop, never from within these functions. */
MMImsAccessControl *mm_ims_access_control_new    (MMIfaceModemIms          *modem,
                                                  guint                     slot,
                                                  const MMImsAccessEvents  *events,
                                                  gpointer                  user_data);
void                mm_ims_access_control_free   (MMImsAccessControl       *self);

/* Wi-Fi calling on: the card can answer and its identity is known. imei: can be NULL. */
void                mm_ims_access_control_start  (MMImsAccessControl       *self,
                                                  const gchar              *imsi,
                                                  const gchar              *mcc,
                                                  const gchar              *mnc,
                                                  const gchar              *imei);
/* Off, or the card is gone. The plugin has ended the registration before. */
void                mm_ims_access_control_stop   (MMImsAccessControl       *self);

/* What the mobile network has. rsrp in dBm, 0: not known */
void                mm_ims_access_control_set_cell (MMImsAccessControl     *self,
                                                    MMImsCell               cell,
                                                    gboolean                roaming,
                                                    gint                    rsrp);
/* A tunnel is being set up for a registration that is on LTE. Some networks take the bearer away then. */
gboolean            mm_ims_access_control_is_coming (MMImsAccessControl    *self);
/* A call: nothing is moved, and no tunnel begun */
void                mm_ims_access_control_set_busy (MMImsAccessControl     *self,
                                                    gboolean                busy);

/* Answers to move(). moved(LTE): the tunnel is not used any more. failed(): there is no registration on that access; it is
 * left alone for a while. TRUE: the one over WLAN was not ended yet and stays, else it has to end now, too.
 * failed(LTE) can also come later, when a registration over LTE has not lasted. */
void                mm_ims_access_control_moved  (MMImsAccessControl       *self,
                                                  MMImsAccess               access);
gboolean            mm_ims_access_control_failed (MMImsAccessControl       *self,
                                                  MMImsAccess               access);

/* The state of the registration over WLAN, for the clients as well. Without one for long the other access is tried. */
void                mm_ims_access_control_status (MMImsAccessControl       *self,
                                                  const MMImsStatus        *status);

/* What the clients see, for load_status() */
void                mm_ims_access_control_get_status (MMImsAccessControl   *self,
                                                      MMImsStatus          *status);

/* The answer of the card, see mm_ims_channel_send_aka() */
void                mm_ims_access_control_answer (MMImsAccessControl       *self,
                                                  guint64                   id,
                                                  const gchar              *result,
                                                  const gchar              *res,
                                                  const gchar              *ck,
                                                  const gchar              *ik,
                                                  const gchar              *auts);

#endif /* MM_IMS_ACCESS_H */
