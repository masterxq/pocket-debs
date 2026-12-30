/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Voice over IMS: the D-Bus interface io.github.masterxq.ModemManager1.Modem.Ims of a modem object.
 */

#ifndef MM_IFACE_MODEM_IMS_H
#define MM_IFACE_MODEM_IMS_H

#include <glib-object.h>
#include <gio/gio.h>

#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-iface-modem.h"
#include "mm-ims-settings.h"

#define MM_TYPE_IFACE_MODEM_IMS mm_iface_modem_ims_get_type ()
G_DECLARE_INTERFACE (MMIfaceModemIms, mm_iface_modem_ims, MM, IFACE_MODEM_IMS, MMIfaceModem)

/* The name GDBus code generation gives the interface ("modem-ims"): MmGdbusObjectSkeleton, which does not know it,
 * notifies a property of this name when the interface is added. */
#define MM_IFACE_MODEM_IMS_DBUS_SKELETON "modem-ims"

typedef enum { /*< skip >*/
    MM_IMS_UNKNOWN,
    MM_IMS_NO,
    MM_IMS_YES,
    MM_IMS_PENDING, /* registration only */
} MMImsAnswer;

typedef enum { /*< skip >*/
    MM_IMS_REASON_UNKNOWN,
    MM_IMS_REASON_NONE,
    MM_IMS_REASON_TIMEOUT,
    MM_IMS_REASON_ERROR,
    MM_IMS_REASON_NOT_SUPPORTED,
    MM_IMS_REASON_NOT_PROVISIONED,       /* the provider does not allow it for this SIM */
    MM_IMS_REASON_VERSION_MISMATCH,
    MM_IMS_REASON_NO_NETWORK,
    MM_IMS_REASON_DATA_REJECTED,
    MM_IMS_REASON_EPDG_UNREACHABLE,
    MM_IMS_REASON_SIM_REJECTED,
    MM_IMS_REASON_REGISTRATION_REJECTED,
    MM_IMS_REASON_REGISTRATION_EXPIRED,
    MM_IMS_REASON_TUNNEL_LOST,
} MMImsReason;

/* All zero: nothing is known */
typedef struct {
    MMImsAnswer supported;        /* this SIM and its provider allow it; what the model offers is checked elsewhere */
    MMImsAnswer registration;     /* registered at IMS over this access */
    MMImsAnswer voice;            /* the registration includes telephony (MMTEL) */
    MMImsReason reason;           /* why it is not supported or not registered */
    gint64      registered_until; /* CLOCK_BOOTTIME in ms; 0 if the modem does not tell */
} MMImsStatus;

/* What a plugin implements. Without check_support() and set_desired(), or if the phone model offers nothing, none of
 * these is ever called and there is no D-Bus interface. */
struct _MMIfaceModemImsInterface {
    GTypeInterface g_iface;

    /* What the modem software can do, whatever SIM there is (async). Required */
    void     (* check_support)        (MMIfaceModemIms      *self,
                                       GAsyncReadyCallback   callback,
                                       gpointer              user_data);
    gboolean (* check_support_finish) (MMIfaceModemIms      *self,
                                       GAsyncResult         *res,
                                       gboolean             *volte,
                                       gboolean             *vowifi,
                                       GError              **error);

    /* Put the wish for this SIM into force (async). Required
     *
     * Called each time the modem is enabled and after a change, one at a time, never during a call ModemManager knows.
     * The modem may already have these settings: change only what differs. It may change its configuration, profiles and
     * its registration in the network for this. Success means that the modem took them; the registration at IMS is
     * reported later. After an error the wish stays stored, clients see the reason "error".
     *
     * MM_CORE_ERROR_RETRY means "not now", for example because of a call on another SIM of the same modem: no error for
     * clients, only ChangePending. It is called again after mm_iface_modem_ims_retry_desired(), and as always at the
     * end of a call of this SIM, after a change and the next time the modem is enabled. */
    void     (* set_desired)        (MMIfaceModemIms      *self,
                                     gboolean              volte,
                                     gboolean              vowifi,
                                     GAsyncReadyCallback   callback,
                                     gpointer              user_data);
    gboolean (* set_desired_finish) (MMIfaceModemIms      *self,
                                     GAsyncResult         *res,
                                     GError              **error);

    /* Reports of the modem, passed on with mm_iface_modem_ims_update_status() (async) */
    void     (* enable_unsolicited_events)         (MMIfaceModemIms      *self,
                                                    GAsyncReadyCallback   callback,
                                                    gpointer              user_data);
    gboolean (* enable_unsolicited_events_finish)  (MMIfaceModemIms      *self,
                                                    GAsyncResult         *res,
                                                    GError              **error);
    void     (* disable_unsolicited_events)        (MMIfaceModemIms      *self,
                                                    GAsyncReadyCallback   callback,
                                                    gpointer              user_data);
    gboolean (* disable_unsolicited_events_finish) (MMIfaceModemIms      *self,
                                                    GAsyncResult         *res,
                                                    GError              **error);

    /* Ask for the present status of each access, after enabling and after a resume (async). A report that comes in
     * meanwhile is newer and wins. */
    void     (* load_status)        (MMIfaceModemIms      *self,
                                     GAsyncReadyCallback   callback,
                                     gpointer              user_data);
    gboolean (* load_status_finish) (MMIfaceModemIms      *self,
                                     GAsyncResult         *res,
                                     MMImsStatus           status[MM_IMS_ACCESS_N],
                                     GError              **error);
};

/* For plugins: a report of the modem. Ignored for an access that is not offered and while the modem is not enabled. */
void     mm_iface_modem_ims_update_status (MMIfaceModemIms   *self,
                                           MMImsAccess        access,
                                           const MMImsStatus *status);

/* For plugins: what set_desired() answered with MM_CORE_ERROR_RETRY can be tried again. Calls it with the present wish, or
 * after the end of a call of this SIM; does nothing if there is nothing to set (any more). */
void     mm_iface_modem_ims_retry_desired (MMIfaceModemIms   *self);

/* For plugins: the wish stored for this SIM, FALSE if it is not offered or not known. Valid as soon as the modem has
 * its SIM object, so already in setup_carrier_config() and before the radio is switched on; until check_support() has
 * run it goes by the phone model alone. During a call a new wish may not be in force yet. */
gboolean mm_iface_modem_ims_get_desired   (MMIfaceModemIms   *self,
                                           MMImsAccess        access);

/* For the Voice interface: a complete list of the calls was reported, and whether there are any */
void     mm_iface_modem_ims_calls_reported (MMIfaceModemIms  *self,
                                            gboolean          has_any);

/* Initialize IMS interface (async) */
void     mm_iface_modem_ims_initialize        (MMIfaceModemIms      *self,
                                               GCancellable         *cancellable,
                                               GAsyncReadyCallback   callback,
                                               gpointer              user_data);
gboolean mm_iface_modem_ims_initialize_finish (MMIfaceModemIms      *self,
                                               GAsyncResult         *res,
                                               GError              **error);

/* Enable IMS interface (async) */
void     mm_iface_modem_ims_enable        (MMIfaceModemIms      *self,
                                           GCancellable         *cancellable,
                                           GAsyncReadyCallback   callback,
                                           gpointer              user_data);
gboolean mm_iface_modem_ims_enable_finish (MMIfaceModemIms      *self,
                                           GAsyncResult         *res,
                                           GError              **error);

/* Disable IMS interface (async) */
void     mm_iface_modem_ims_disable        (MMIfaceModemIms      *self,
                                            GAsyncReadyCallback   callback,
                                            gpointer              user_data);
gboolean mm_iface_modem_ims_disable_finish (MMIfaceModemIms      *self,
                                            GAsyncResult         *res,
                                            GError              **error);

#if defined WITH_SUSPEND_RESUME
/* Sync IMS interface (async) */
void     mm_iface_modem_ims_sync        (MMIfaceModemIms      *self,
                                         GAsyncReadyCallback   callback,
                                         gpointer              user_data);
gboolean mm_iface_modem_ims_sync_finish (MMIfaceModemIms      *self,
                                         GAsyncResult         *res,
                                         GError              **error);
#endif

/* Shutdown IMS interface */
void     mm_iface_modem_ims_shutdown (MMIfaceModemIms *self);

/* Bind properties for simple GetStatus() */
void     mm_iface_modem_ims_bind_simple_status (MMIfaceModemIms *self,
                                                MMSimpleStatus  *status);

#endif /* MM_IFACE_MODEM_IMS_H */
