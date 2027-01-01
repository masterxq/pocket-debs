/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The net device of the bearer for IMS: addresses without any use for other
 * traffic of the phone.
 */

#ifndef MM_IMS_NETDEV_MTK_ECCCI_H
#define MM_IMS_NETDEV_MTK_ECCCI_H

#include <gio/gio.h>

typedef struct _MMImsNetdevMtkEccci MMImsNetdevMtkEccci;

/* The addresses may have changed, or the device is gone */
typedef void (* MMImsNetdevMtkEccciChanged) (MMImsNetdevMtkEccci *self,
                                             gpointer             user_data);

/* Takes the device down and everything off it, and makes sure that it gets no default route, no other routes and no
 * addresses by itself, also if someone else switches it on. The same device again: one more reference. */
MMImsNetdevMtkEccci *mm_ims_netdev_mtk_eccci_new   (const gchar                  *name,
                                                    GError                      **error);

/* Sets the device up. ipv6: the link-local address with the interface identifier the network assigned, or ipv4: the
 * address; exactly one of them. The global IPv6 address comes later, with a router advertisement. */
gboolean             mm_ims_netdev_mtk_eccci_start (MMImsNetdevMtkEccci          *self,
                                                    const gchar                  *ipv4,
                                                    const gchar                  *ipv6,
                                                    guint                         mtu,
                                                    MMImsNetdevMtkEccciChanged    changed,
                                                    gpointer                      user_data,
                                                    GError                      **error);
/* Takes the addresses away and switches the device off; changed() is not called any more */
void                 mm_ims_netdev_mtk_eccci_stop  (MMImsNetdevMtkEccci          *self);

/* Also restores the settings: the next bearer on the device can be the one for the internet. Not before its PDN is gone. */
void                 mm_ims_netdev_mtk_eccci_free  (MMImsNetdevMtkEccci          *self);

/* A bearer for the internet has got the device: as free(), for all who have it */
void                 mm_ims_netdev_mtk_eccci_give_back (const gchar              *name);

/* Whether the address is still on the device and may be used; NULL: any. Returns the one to use, else NULL. */
gchar               *mm_ims_netdev_mtk_eccci_get_address (MMImsNetdevMtkEccci    *self,
                                                          const gchar            *address);

#endif /* MM_IMS_NETDEV_MTK_ECCCI_H */
