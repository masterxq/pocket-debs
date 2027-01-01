/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The private channel to the IMS service (imsd): a socket for each SIM slot,
 * the check of who is there, and the messages. When to say what is decided in
 * mm-ims-mtk-eccci.c.
 */

#ifndef MM_IMS_CHANNEL_MTK_ECCCI_H
#define MM_IMS_CHANNEL_MTK_ECCCI_H

#include <gio/gio.h>

#include "mm-iface-modem-ims.h"
#include "mm-modem-helpers-mtk-eccci.h"

typedef struct _MMImsChannelMtkEccci MMImsChannelMtkEccci;

/* The serving cell of LTE */
typedef struct {
    gchar  *plmn; /* of the network, NULL: not known */
    gulong  tac;
    gulong  cell;
} MMImsChannelMtkEccciCell;

/* One card and one bearer */
typedef struct {
    const gchar *imsi;
    const gchar *mcc;
    const gchar *mnc;
    const gchar *imei;      /* 15 digits, NULL: not known */
    const gchar *dev;
    const gchar *address;
    const gchar *pcscf;     /* 1 to 8, separated by commas, in the order of the network */
    const gchar *emergency; /* separated by commas, NULL: none */
    guint        ebi;       /* EPS bearer identity of the bearer, 0: not known */
    const MMImsChannelMtkEccciCell *cell; /* NULL: the bearer is the tunnel over WLAN */
} MMImsChannelMtkEccciSession;

#define MM_IMS_CHANNEL_MTK_ECCCI_NAME_LEN 16

/* A word about a call, see mm-ims-channel-mtk-eccci.c */
typedef struct {
    const gchar *call;   /* its name */
    const gchar *state;
    const gchar *number; /* incoming; NULL: withheld */
    const gchar *reason; /* ended */
    gboolean     leg;    /* incoming: the modem reports it, too */
    gboolean     retry;  /* ended: can be made circuit switched */
} MMImsChannelMtkEccciCall;

/* What the service says. The channel may be closed in each of them, but not freed. */
typedef struct {
    void (* connected)       (gpointer           user_data); /* the versions fit */
    void (* disconnected)    (gpointer           user_data); /* after connected() */
    void (* version_differs) (gpointer           user_data);
    /* of the running generation, others are dropped */
    void (* aka)             (guint64            id,
                              const gchar       *app,
                              const gchar       *rand,
                              const gchar       *autn,
                              gpointer           user_data);
    void (* net)             (guint64            id,
                              gpointer           user_data);
    void (* status)          (const MMImsStatus *status,
                              gpointer           user_data);
    void (* stopped)         (gpointer           user_data);
    void (* calls)           (gboolean           ready,
                              gpointer           user_data);
    /* the last ones can come right before disconnected() */
    void (* call)            (const MMImsChannelMtkEccciCall *call,
                              gpointer                        user_data);
    /* of a switch or dtmf */
    void (* done)            (guint64            id,
                              gboolean           ok,
                              gpointer           user_data);
} MMImsChannelMtkEccciEvents;

/* Whether the service is installed: its account and the directory for the sockets */
gboolean              mm_ims_channel_mtk_eccci_available (void);

MMImsChannelMtkEccci *mm_ims_channel_mtk_eccci_new   (guint                              slot,
                                                      gpointer                           log_object,
                                                      const MMImsChannelMtkEccciEvents  *events,
                                                      gpointer                           user_data);
void                  mm_ims_channel_mtk_eccci_free  (MMImsChannelMtkEccci              *self);

/* The socket is there from open() to close() */
gboolean              mm_ims_channel_mtk_eccci_open  (MMImsChannelMtkEccci              *self,
                                                      GError                           **error);
void                  mm_ims_channel_mtk_eccci_close (MMImsChannelMtkEccci              *self);
gboolean              mm_ims_channel_mtk_eccci_is_connected (MMImsChannelMtkEccci       *self);

/* A new generation; ends the one before without a word to the network. It goes on until end_generation(), also without
 * a connection: then send_session() has to follow connected(). */
void mm_ims_channel_mtk_eccci_begin_generation (MMImsChannelMtkEccci              *self);
void mm_ims_channel_mtk_eccci_end_generation   (MMImsChannelMtkEccci              *self);

void mm_ims_channel_mtk_eccci_send_session     (MMImsChannelMtkEccci              *self,
                                                const MMImsChannelMtkEccciSession *session,
                                                gboolean                           service);
/* id 0: not asked for; ebi, voice_ebi: of the bearer and of the dedicated one for the sound, 0: none */
void mm_ims_channel_mtk_eccci_send_net         (MMImsChannelMtkEccci              *self,
                                                guint64                            id,
                                                gboolean                           service,
                                                guint                              ebi,
                                                guint                              voice_ebi,
                                                const MMImsChannelMtkEccciCell    *cell); /* NULL: over WLAN */
void mm_ims_channel_mtk_eccci_send_aka         (MMImsChannelMtkEccci              *self,
                                                guint64                            id,
                                                const MMMtkEccciAka               *aka);
/* network: the bearer still carries, the service can deregister; limit: ms until the bearer is taken down */
void mm_ims_channel_mtk_eccci_send_stop        (MMImsChannelMtkEccci              *self,
                                                const gchar                       *reason,
                                                gboolean                           network,
                                                guint                              limit);

/* Calls, with a service that has them (it said so with calls()). name: letters and digits. When the message cannot be
 * sent the channel closes, before the function returns. */
void mm_ims_channel_mtk_eccci_dial             (MMImsChannelMtkEccci              *self,
                                                const gchar                       *name,
                                                const gchar                       *number);
void mm_ims_channel_mtk_eccci_accept           (MMImsChannelMtkEccci              *self,
                                                const gchar                       *name);
/* reason: NULL, "busy" or "other-way" */
void mm_ims_channel_mtk_eccci_hangup           (MMImsChannelMtkEccci              *self,
                                                const gchar                       *name,
                                                const gchar                       *reason);
/* Holds one call, or ends it, and then answers or resumes another. Either name can be NULL. done() follows. */
void mm_ims_channel_mtk_eccci_switch           (MMImsChannelMtkEccci              *self,
                                                guint64                            id,
                                                const gchar                       *from,
                                                const gchar                       *to,
                                                gboolean                           end);
/* digits: 0-9 * # A-D. done() follows. */
void mm_ims_channel_mtk_eccci_dtmf             (MMImsChannelMtkEccci              *self,
                                                guint64                            id,
                                                const gchar                       *name,
                                                const gchar                       *digits);
/* Closes the connection: the service does nothing any more for what it has not announced, and ends its calls */
void mm_ims_channel_mtk_eccci_drop             (MMImsChannelMtkEccci              *self);

#endif /* MM_IMS_CHANNEL_MTK_ECCCI_H */
