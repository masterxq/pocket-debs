/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Based on mm-plugin-mtk-ccci from plinius-mainline (GPL-2.0-or-later).
 * Copyright (C) 2026 Jan Benedikt <karagos01@gmail.com>
 * Copyright (C) 2026 lisbon port
 */

#ifndef MM_BROADBAND_BEARER_MTK_ECCCI_H
#define MM_BROADBAND_BEARER_MTK_ECCCI_H

#include <glib.h>
#include <glib-object.h>

#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-broadband-bearer.h"
#include "mm-broadband-modem.h"
#include "mm-ims-netdev-mtk-eccci.h"

#define MM_TYPE_BROADBAND_BEARER_MTK_ECCCI            (mm_broadband_bearer_mtk_eccci_get_type ())
#define MM_BROADBAND_BEARER_MTK_ECCCI(obj)            (G_TYPE_CHECK_INSTANCE_CAST ((obj), MM_TYPE_BROADBAND_BEARER_MTK_ECCCI, MMBroadbandBearerMtkEccci))
#define MM_BROADBAND_BEARER_MTK_ECCCI_CLASS(klass)    (G_TYPE_CHECK_CLASS_CAST ((klass),  MM_TYPE_BROADBAND_BEARER_MTK_ECCCI, MMBroadbandBearerMtkEccciClass))
#define MM_IS_BROADBAND_BEARER_MTK_ECCCI(obj)         (G_TYPE_CHECK_INSTANCE_TYPE ((obj), MM_TYPE_BROADBAND_BEARER_MTK_ECCCI))
#define MM_IS_BROADBAND_BEARER_MTK_ECCCI_CLASS(klass) (G_TYPE_CHECK_CLASS_TYPE ((klass),  MM_TYPE_BROADBAND_BEARER_MTK_ECCCI))
#define MM_BROADBAND_BEARER_MTK_ECCCI_GET_CLASS(obj)  (G_TYPE_INSTANCE_GET_CLASS ((obj),  MM_TYPE_BROADBAND_BEARER_MTK_ECCCI, MMBroadbandBearerMtkEccciClass))

typedef struct _MMBroadbandBearerMtkEccci MMBroadbandBearerMtkEccci;
typedef struct _MMBroadbandBearerMtkEccciClass MMBroadbandBearerMtkEccciClass;
typedef struct _MMBroadbandBearerMtkEccciPrivate MMBroadbandBearerMtkEccciPrivate;

struct _MMBroadbandBearerMtkEccci {
    MMBroadbandBearer                 parent;
    MMBroadbandBearerMtkEccciPrivate *priv;
};

struct _MMBroadbandBearerMtkEccciClass {
    MMBroadbandBearerClass parent;
};

GType mm_broadband_bearer_mtk_eccci_get_type (void);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (MMBroadbandBearerMtkEccci, g_object_unref)

void          mm_broadband_bearer_mtk_eccci_new        (MMBroadbandModem     *modem,
                                                        MMBearerProperties   *config,
                                                        GCancellable         *cancellable,
                                                        GAsyncReadyCallback   callback,
                                                        gpointer              user_data);
MMBaseBearer *mm_broadband_bearer_mtk_eccci_new_finish (GAsyncResult         *res,
                                                        GError              **error);

/* "+EIF: <id>, ifdown": disconnects the bearer if it is connected on interface <id>;
 * returns whether <id> is the interface of the bearer */
gboolean      mm_broadband_bearer_mtk_eccci_eif_ifdown (MMBroadbandBearerMtkEccci *self,
                                                        gint                       eif_id);

/* The net device of a bearer for IMS from before it is connected until its PDN is gone, else NULL */
MMImsNetdevMtkEccci *mm_broadband_bearer_mtk_eccci_peek_ims_netdev (MMBroadbandBearerMtkEccci *self);

/* The active PDN: its id, -1: none, and its EPS bearer identity, 0: not reported */
gint                 mm_broadband_bearer_mtk_eccci_get_pdn         (MMBroadbandBearerMtkEccci *self,
                                                                    guint                     *ebi);

#endif /* MM_BROADBAND_BEARER_MTK_ECCCI_H */
