/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Plugin for the simulated modem of run.py: the smallest one that controls voice over IMS. The commands are invented:
 *
 *   AT+XIMS=?                      -> +XIMS: <volte>,<vowifi>       what the modem software can do
 *   AT+XIMS=<volte>,<vowifi>                                        the wish
 *   AT+XIMSR=<0|1>                                                  reports on or off
 *   AT+XIMS?                       -> a line for each access, like a report but with the prefix +XIMSS:
 *   +XIMS: <access>,<supported>,<registration>,<voice>,<reason>,<ms until the registration ends, 0: not known>
 *                                                                   numbers of the enumerations in mm-iface-modem-ims.h
 *   AT+XIMSC=<volte>,<vowifi>      configuration chosen for a card with a wish, before the radio is on
 *                                  +CME ERROR: 14: not now; +XIMSA reports that it can be tried again
 *   +XACCESS: <n>                  report: how the call goes, a number of MMImsCallAccess. This modem chooses the access, makes
 *                                  the tunnel and moves calls by itself, and does Wi-Fi calling without its radio
 *   +XCALLS                        report: the calls have changed
 *   +XSIM                                                           report: the SIM card was changed
 */

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <ModemManager.h>
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-plugin-common.h"
#include "mm-broadband-modem.h"
#include "mm-base-modem-at.h"
#include "mm-iface-modem.h"
#include "mm-iface-modem-ims.h"
#include "mm-iface-modem-voice.h"
#include "mm-log-object.h"

#define STATUS_FIELDS " (\\d),(\\d+),(\\d+),(\\d+),(\\d+),(\\d+)\\r\\n"

/*****************************************************************************/
/* Modem */

typedef struct { MMBroadbandModem parent; MMImsCallAccess call_access; } MMBroadbandModemImsTest;
typedef struct { MMBroadbandModemClass parent; } MMBroadbandModemImsTestClass;

static void iface_modem_init (MMIfaceModemInterface *iface);
static void iface_modem_ims_init (MMIfaceModemImsInterface *iface);

GType mm_broadband_modem_ims_test_get_type (void);
G_DEFINE_TYPE_WITH_CODE (MMBroadbandModemImsTest, mm_broadband_modem_ims_test, MM_TYPE_BROADBAND_MODEM,
                         G_IMPLEMENT_INTERFACE (MM_TYPE_IFACE_MODEM, iface_modem_init)
                         G_IMPLEMENT_INTERFACE (MM_TYPE_IFACE_MODEM_IMS, iface_modem_ims_init))

static MMImsAccess
status_parse (GMatchInfo  *match,
              MMImsStatus *status)
{
    struct timespec now;
    gint64          n[6];
    guint           i;

    for (i = 0; i < G_N_ELEMENTS (n); i++) {
        g_autofree gchar *field = g_match_info_fetch (match, i + 1);

        n[i] = g_ascii_strtoll (field, NULL, 10);
    }
    clock_gettime (CLOCK_BOOTTIME, &now);
    *status = (MMImsStatus) {
        .supported        = n[1],
        .registration     = n[2],
        .voice            = n[3],
        .reason           = n[4],
        .registered_until = n[5] ? (gint64) now.tv_sec * 1000 + now.tv_nsec / 1000000 + n[5] : 0,
    };
    return n[0] ? MM_IMS_ACCESS_WLAN : MM_IMS_ACCESS_LTE;
}

static void
status_report (MMPortSerialAt  *port,
               GMatchInfo      *match,
               MMIfaceModemIms *self)
{
    MMImsStatus status;
    MMImsAccess access = status_parse (match, &status);

    mm_iface_modem_ims_update_status (self, access, &status);
}

static void
sim_report (MMPortSerialAt *port,
            GMatchInfo     *match,
            MMIfaceModem   *self)
{
    mm_iface_modem_process_sim_event (self);
}

static void
again_report (MMPortSerialAt  *port,
              GMatchInfo      *match,
              MMIfaceModemIms *self)
{
    mm_iface_modem_ims_retry_desired (self);
}

static void
calls_report (MMPortSerialAt    *port,
              GMatchInfo        *match,
              MMIfaceModemVoice *self)
{
    mm_iface_modem_voice_reload_all_calls (self, NULL, NULL);
}

static void
access_report (MMPortSerialAt          *port,
               GMatchInfo              *match,
               MMBroadbandModemImsTest *self)
{
    g_autofree gchar *field = g_match_info_fetch (match, 1);

    self->call_access = atoi (field);
    mm_iface_modem_ims_call_access_changed (MM_IFACE_MODEM_IMS (self));
}

static MMImsCallAccess
call_access (MMIfaceModemIms *self)
{
    return ((MMBroadbandModemImsTest *) self)->call_access;
}

static gboolean
command_finish (MMIfaceModemIms  *self,
                GAsyncResult     *res,
                GError          **error)
{
    return !!mm_base_modem_at_command_finish (MM_BASE_MODEM (self), res, error);
}

/* The step in which a modem picks its configuration for the operator of the card */
static void
setup_carrier_config (MMIfaceModem        *self,
                      const gchar         *imsi,
                      const gchar         *mapping,
                      GAsyncReadyCallback  callback,
                      gpointer             user_data)
{
    gboolean          volte = mm_iface_modem_ims_get_desired (MM_IFACE_MODEM_IMS (self), MM_IMS_ACCESS_LTE);
    gboolean          vowifi = mm_iface_modem_ims_get_desired (MM_IFACE_MODEM_IMS (self), MM_IMS_ACCESS_WLAN);
    g_autofree gchar *command = g_strdup_printf ("+XIMSC=%d,%d", volte, vowifi);

    mm_base_modem_at_command (MM_BASE_MODEM (self), volte || vowifi ? command : "", 5, FALSE, callback, user_data);
}

static gboolean
setup_carrier_config_finish (MMIfaceModem  *self,
                             GAsyncResult  *res,
                             GError       **error)
{
    return !!mm_base_modem_at_command_finish (MM_BASE_MODEM (self), res, error);
}

static void
iface_modem_init (MMIfaceModemInterface *iface)
{
    iface->setup_carrier_config = setup_carrier_config;
    iface->setup_carrier_config_finish = setup_carrier_config_finish;
}

static void
check_support (MMIfaceModemIms     *self,
               GAsyncReadyCallback  callback,
               gpointer             user_data)
{
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+XIMS=?", 5, FALSE, callback, user_data);
}

static gboolean
check_support_finish (MMIfaceModemIms  *self,
                      GAsyncResult     *res,
                      gboolean         *volte,
                      gboolean         *vowifi,
                      GError          **error)
{
    const gchar *reply = mm_base_modem_at_command_finish (MM_BASE_MODEM (self), res, error);

    if (!reply)
        return FALSE;
    if (sscanf (reply, "+XIMS: %d,%d", volte, vowifi) != 2) {
        g_set_error (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "unexpected reply: %s", reply);
        return FALSE;
    }
    return TRUE;
}

static void
set_desired (MMIfaceModemIms     *self,
             gboolean             volte,
             gboolean             vowifi,
             GAsyncReadyCallback  callback,
             gpointer             user_data)
{
    g_autofree gchar *command = g_strdup_printf ("+XIMS=%d,%d", volte, vowifi);

    mm_base_modem_at_command (MM_BASE_MODEM (self), command, 5, FALSE, callback, user_data);
}

static gboolean
set_desired_finish (MMIfaceModemIms  *self,
                    GAsyncResult     *res,
                    GError          **error)
{
    GError *inner_error = NULL;

    if (command_finish (self, res, &inner_error))
        return TRUE;
    if (g_error_matches (inner_error, MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_SIM_BUSY)) {
        g_clear_error (&inner_error);
        inner_error = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_RETRY, "call on the other SIM");
    }
    g_propagate_error (error, inner_error);
    return FALSE;
}

static void
enable_unsolicited_events (MMIfaceModemIms     *self,
                           GAsyncReadyCallback  callback,
                           gpointer             user_data)
{
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+XIMSR=1", 5, FALSE, callback, user_data);
}

static void
disable_unsolicited_events (MMIfaceModemIms     *self,
                            GAsyncReadyCallback  callback,
                            gpointer             user_data)
{
    if (mm_iface_modem_ims_stays_on (self)) {
        /* ModemManager closes the ports */
        mm_port_serial_open (MM_PORT_SERIAL (mm_base_modem_peek_port_primary (MM_BASE_MODEM (self))), NULL);
        mm_port_serial_open (MM_PORT_SERIAL (mm_base_modem_peek_port_secondary (MM_BASE_MODEM (self))), NULL);
        mm_base_modem_at_command (MM_BASE_MODEM (self), "", 5, FALSE, callback, user_data);
        return;
    }
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+XIMSR=0", 5, FALSE, callback, user_data);
}

static void
load_status (MMIfaceModemIms     *self,
             GAsyncReadyCallback  callback,
             gpointer             user_data)
{
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+XIMS?", 5, FALSE, callback, user_data);
}

static gboolean
load_status_finish (MMIfaceModemIms  *self,
                    GAsyncResult     *res,
                    MMImsStatus       status[MM_IMS_ACCESS_N],
                    GError          **error)
{
    g_autoptr(GRegex)      regex = NULL;
    g_autoptr(GMatchInfo)  match = NULL;
    g_autofree gchar      *lines = NULL;
    const gchar           *reply = mm_base_modem_at_command_finish (MM_BASE_MODEM (self), res, error);

    if (!reply)
        return FALSE;
    lines = g_strconcat (reply, "\r\n", NULL);
    regex = g_regex_new ("\\+XIMSS:" STATUS_FIELDS, G_REGEX_RAW, 0, NULL);
    for (g_regex_match (regex, lines, 0, &match); g_match_info_matches (match); g_match_info_next (match, NULL)) {
        MMImsStatus one;
        MMImsAccess access = status_parse (match, &one);

        status[access] = one;
    }
    return TRUE;
}

static void
iface_modem_ims_init (MMIfaceModemImsInterface *iface)
{
    iface->check_support = check_support;
    iface->check_support_finish = check_support_finish;
    iface->set_desired = set_desired;
    iface->set_desired_finish = set_desired_finish;
    iface->enable_unsolicited_events = enable_unsolicited_events;
    iface->enable_unsolicited_events_finish = command_finish;
    iface->disable_unsolicited_events = disable_unsolicited_events;
    iface->disable_unsolicited_events_finish = command_finish;
    iface->load_status = load_status;
    iface->load_status_finish = load_status_finish;
    iface->call_access = call_access;
    iface->wlan_without_radio = TRUE;
}

static void
add_report (MMBroadbandModem               *self,
            MMPortSerialAt                 *port,
            const gchar                    *pattern,
            MMPortSerialAtUnsolicitedMsgFn  callback)
{
    g_autofree gchar  *line = g_strconcat ("\\r\\n", pattern, NULL);
    g_autoptr(GRegex)  regex = g_regex_new (line, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);

    mm_port_serial_at_add_unsolicited_msg_handler (port, regex, callback, self, NULL);
}

static void
setup_ports (MMBroadbandModem *self)
{
    MMPortSerialAt *ports[2];
    guint           i;

    MM_BROADBAND_MODEM_CLASS (mm_broadband_modem_ims_test_parent_class)->setup_ports (self);

    ports[0] = mm_base_modem_peek_port_primary (MM_BASE_MODEM (self));
    ports[1] = mm_base_modem_peek_port_secondary (MM_BASE_MODEM (self));
    for (i = 0; i < G_N_ELEMENTS (ports); i++) {
        if (!ports[i])
            continue;
        add_report (self, ports[i], "\\+XIMS:" STATUS_FIELDS, (MMPortSerialAtUnsolicitedMsgFn) status_report);
        add_report (self, ports[i], "\\+XIMSA\\r\\n", (MMPortSerialAtUnsolicitedMsgFn) again_report);
        add_report (self, ports[i], "\\+XCALLS\\r\\n", (MMPortSerialAtUnsolicitedMsgFn) calls_report);
        add_report (self, ports[i], "\\+XACCESS: (\\d)\\r\\n", (MMPortSerialAtUnsolicitedMsgFn) access_report);
        add_report (self, ports[i], "\\+XSIM\\r\\n", (MMPortSerialAtUnsolicitedMsgFn) sim_report);
    }
}

static void
mm_broadband_modem_ims_test_init (MMBroadbandModemImsTest *self)
{
}

static void
mm_broadband_modem_ims_test_class_init (MMBroadbandModemImsTestClass *klass)
{
    MM_BROADBAND_MODEM_CLASS (klass)->setup_ports = setup_ports;
}

/*****************************************************************************/
/* Plugin */

#define MM_TYPE_PLUGIN_IMS_TEST mm_plugin_ims_test_get_type ()
MM_DEFINE_PLUGIN (IMS_TEST, ims_test, ImsTest)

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
    return g_object_new (mm_broadband_modem_ims_test_get_type (),
                         MM_BASE_MODEM_DEVICE,                uid,
                         MM_BASE_MODEM_PHYSDEV,               physdev,
                         MM_BASE_MODEM_DRIVERS,               drivers,
                         MM_BASE_MODEM_PLUGIN,                mm_plugin_get_name (self),
                         MM_BASE_MODEM_VENDOR_ID,             vendor,
                         MM_BASE_MODEM_PRODUCT_ID,            product,
                         MM_BASE_MODEM_DATA_NET_SUPPORTED,    TRUE,
                         MM_BASE_MODEM_DATA_TTY_SUPPORTED,    TRUE,
                         MM_IFACE_MODEM_CARRIER_CONFIG_MAPPING, "test",
                         NULL);
}

MM_PLUGIN_NAMED_CREATOR_SCOPE MMPlugin *
mm_plugin_create_ims_test (void)
{
    static const gchar *subsystems[] = { "virtual", NULL };

    return g_object_new (MM_TYPE_PLUGIN_IMS_TEST,
                         MM_PLUGIN_NAME,               MM_MODULE_NAME,
                         MM_PLUGIN_ALLOWED_SUBSYSTEMS, subsystems,
                         MM_PLUGIN_ALLOWED_AT,         TRUE,
                         NULL);
}

static void
mm_plugin_ims_test_init (MMPluginImsTest *self)
{
}

static void
mm_plugin_ims_test_class_init (MMPluginImsTestClass *klass)
{
    MM_PLUGIN_CLASS (klass)->create_modem = create_modem;
}
