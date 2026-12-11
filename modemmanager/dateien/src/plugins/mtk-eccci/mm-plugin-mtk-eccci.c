/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Plugin for the MediaTek modem of the MT6785 behind the ECCCI driver: the
 * AT channel is a WWAN port (wwan0at0), data goes over the ccmniN net
 * devices. Ports are claimed through the ID_MM_MTK_ECCCI tag set by
 * 77-mm-mtk-eccci.rules. Dual SIM: the AT channels are gsmtty devices of the
 * 27.010 multiplexer, one modem per SIM (see mm-broadband-modem-mtk-eccci.c).
 *
 * Based on mm-plugin-mtk-ccci from plinius-mainline (GPL-2.0-or-later).
 * Copyright (C) 2026 Jan Benedikt <karagos01@gmail.com>
 * Copyright (C) 2026 lisbon port
 */

#include <string.h>
#include <gmodule.h>

#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-plugin-common.h"
#include "mm-port-probe.h"
#include "mm-log-object.h"
#include "mm-broadband-modem-mtk-eccci.h"

#define MM_TYPE_PLUGIN_MTK_ECCCI mm_plugin_mtk_eccci_get_type ()
MM_DEFINE_PLUGIN (MTK_ECCCI, mtk_eccci, MtkEccci)

static MMBaseModem *
create_modem (MMPlugin     *self,
              const gchar  *uid,
              const gchar  *physdev,
              const gchar **drivers,
              guint16       vendor,
              guint16       product,
              guint16       subsystem_vendor,
              guint16       subsystem_device,
              GList        *probes,
              GError      **error)
{
    return MM_BASE_MODEM (mm_broadband_modem_mtk_eccci_new (uid,
                                                            physdev,
                                                            drivers,
                                                            mm_plugin_get_name (self),
                                                            vendor,
                                                            product));
}

/*****************************************************************************/
/* Dual SIM: the modem object of the phone SIM first
 *
 * Programs that use only one modem (they take the first one) should get
 * the phone SIM. Both SIMs
 * show up at the same moment, and ModemManager numbers the modem objects in
 * the order their probing ends, so the ports of the other SIM wait a few
 * seconds before they are probed. */

#define DATA_SIM_PROBE_DELAY 5 /* seconds */

static gboolean
custom_init_finish (MMPortProbe   *probe,
                    GAsyncResult  *result,
                    GError       **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

static gboolean
custom_init_delay_cb (GTask *task)
{
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
    return G_SOURCE_REMOVE;
}

static void
custom_init (MMPortProbe         *probe,
             MMPortSerialAt      *port,
             GCancellable        *cancellable,
             GAsyncReadyCallback  callback,
             gpointer             user_data)
{
    GTask *task;
    guint  sim;

    task = g_task_new (probe, cancellable, callback, user_data);
    sim = (guint) mm_kernel_device_get_property_as_int (mm_port_probe_peek_port (probe), "ID_MM_MTK_ECCCI_SIM");
    if (sim && sim != mm_broadband_modem_mtk_eccci_phone_sim ()) {
        mm_obj_dbg (probe, "SIM %u is not the phone SIM: probing in %u s", sim, DATA_SIM_PROBE_DELAY);
        g_timeout_add_seconds (DATA_SIM_PROBE_DELAY, (GSourceFunc) custom_init_delay_cb, task);
        return;
    }
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

/*****************************************************************************/

MM_PLUGIN_NAMED_CREATOR_SCOPE MMPlugin *
mm_plugin_create_mtk_eccci (void)
{
    static const gchar *subsystems[] = { "wwan", "net", "tty", NULL };
    static const gchar *udev_tags[] = { "ID_MM_MTK_ECCCI", NULL };
    static const MMAsyncMethod custom_init_method = {
        .async  = G_CALLBACK (custom_init),
        .finish = G_CALLBACK (custom_init_finish),
    };

    return MM_PLUGIN (g_object_new (MM_TYPE_PLUGIN_MTK_ECCCI,
                                    MM_PLUGIN_NAME,               MM_MODULE_NAME,
                                    MM_PLUGIN_ALLOWED_SUBSYSTEMS, subsystems,
                                    MM_PLUGIN_ALLOWED_UDEV_TAGS,  udev_tags,
                                    MM_PLUGIN_ALLOWED_AT,         TRUE,
                                    /* Not for QMI/MBIM/XMMRPC: allowing them only switches off the driver
                                     * filter of ModemManager, which drops a device without any kernel
                                     * driver - the modem object of a SIM without net ports has only
                                     * gsmtty devices of the multiplexer (virtual, no driver). All AT
                                     * ports carry an AT port type hint, so nothing else is probed. */
                                    MM_PLUGIN_ALLOWED_QMI,        TRUE,
                                    MM_PLUGIN_ALLOWED_MBIM,       TRUE,
                                    MM_PLUGIN_ALLOWED_XMMRPC,     TRUE,
                                    MM_PLUGIN_CUSTOM_INIT,        &custom_init_method,
                                    NULL));
}

static void
mm_plugin_mtk_eccci_init (MMPluginMtkEccci *self)
{
}

static void
mm_plugin_mtk_eccci_class_init (MMPluginMtkEccciClass *klass)
{
    MMPluginClass *plugin_class = MM_PLUGIN_CLASS (klass);

    plugin_class->create_modem = create_modem;
}
