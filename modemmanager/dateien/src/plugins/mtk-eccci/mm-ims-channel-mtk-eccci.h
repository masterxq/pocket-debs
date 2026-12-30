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
} MMImsChannelMtkEccciSession;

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
/* id 0: not asked for */
void mm_ims_channel_mtk_eccci_send_net         (MMImsChannelMtkEccci              *self,
                                                guint64                            id,
                                                gboolean                           service);
void mm_ims_channel_mtk_eccci_send_aka         (MMImsChannelMtkEccci              *self,
                                                guint64                            id,
                                                const MMMtkEccciAka               *aka);
/* network: the bearer still carries, the service can deregister; limit: ms until the bearer is taken down */
void mm_ims_channel_mtk_eccci_send_stop        (MMImsChannelMtkEccci              *self,
                                                const gchar                       *reason,
                                                gboolean                           network,
                                                guint                              limit);

#endif /* MM_IMS_CHANNEL_MTK_ECCCI_H */
