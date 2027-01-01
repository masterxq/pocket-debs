/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * MediaTek modem of the MT6785 behind the ECCCI driver: a generic AT modem
 * whose data bearers are set up with the MediaTek PDN commands (see
 * mm-broadband-bearer-mtk-eccci.c).
 *
 * The modem keeps PDP contexts written with AT+CGDCONT in non-volatile
 * memory, so this modem never writes them: the 3GPP profile manager
 * refuses to store profiles and the initial EPS bearer settings cannot be
 * changed. Bearers do not go through the generic profile selection.
 *
 * The modem itself is started by the system service (lisbon-mdinit), which
 * hands the AT channel over as soon as the modem is READY. Everything the
 * modem needs on the AT channel before the radio goes on is done here:
 * flight mode when ModemManager takes the modem, the call set-up and the
 * packet service set-up (data settings, APN table, initial attach APN) at
 * every power-up before AT+CFUN=1, and waiting for the SMS part of the
 * modem, which answers only some seconds after READY. Incoming calls are
 * approved (+EAIC) and single calls hung up (AT+CHLD=1<id>).
 *
 * Dual SIM: the system service runs the 27.010 multiplexer on the AT channel
 * and there is one modem object per SIM slot, also for an empty slot (udev:
 * ID_MM_PHYSDEV_UID mtk-eccci-sim1/-sim2, see 77-mm-mtk-eccci.rules); the
 * object of an empty slot stays without SIM (failed, SIM missing) until a SIM
 * is pushed in (see "SIM hot swap"). Each has the command
 * channel of its SIM as primary and the URC channel as secondary port: the
 * modem sends unsolicited messages only on the URC channel, so every handler
 * goes on both ports. Measured on the device: AT+CFUN=4/1 on the channel of
 * a SIM switches only the radio of that SIM (AT+EFUN shows the mask of both),
 * so enabling or disabling one modem object leaves the other one alone, and
 * AT+ERAT on the channel of a SIM sets the radio access of that SIM while its
 * radio is off. The radio commands of both SIMs must not overlap (see "Radio
 * commands"). Settings in /etc/lisbon/modem-sim (telefonkarte=1|2: the
 * phone SIM, its modem object comes first; datenkarte=1|2: the data SIM,
 * by default the other one; netz_telefonkarte = 2g|4g|2g-einmal for the
 * phone SIM unless it is the data SIM, netz_datenkarte = 2g|4g for every
 * other SIM). The roles in effect come from /run/lisbon-modem/rollen when
 * the system service wrote it: with a single SIM in the slots it is phone
 * and data SIM. The data SIM is chosen by
 * hand only (lisbon-modem datensim, or "Mobile Data" on the page of the
 * other SIM in the settings, see "Data SIM" below); a change takes effect
 * when ModemManager probes the modem objects anew. Single SIM (uid
 * mtk-eccci) works as before.
 *
 * Based on mm-plugin-mtk-ccci from plinius-mainline (GPL-2.0-or-later).
 * Copyright (C) 2026 Jan Benedikt <karagos01@gmail.com>
 * Copyright (C) 2026 lisbon port
 */

#include <config.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ModemManager.h>
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-broadband-modem-mtk-eccci.h"
#include "mm-ims-calls-mtk-eccci.h"
#include "mm-ims-mtk-eccci.h"
#include "mm-broadband-bearer-mtk-eccci.h"
#include "mm-base-call.h"
#include "mm-base-modem-at.h"
#include "mm-base-sim.h"
#include "mm-call-list.h"
#include "mm-iface-modem.h"
#include "mm-iface-modem-voice.h"
#include "mm-iface-modem-3gpp.h"
#include "mm-iface-modem-3gpp-profile-manager.h"
#include "mm-iface-modem-3gpp-ussd.h"
#include "mm-iface-modem-messaging.h"
#include "mm-kernel-device.h"
#include "mm-log-object.h"
#include "mm-modem-helpers.h"
#include "mm-modem-helpers-mtk-eccci.h"
#include "mm-sms-part.h"
#include "mm-sms-part-3gpp.h"
#include "mm-ussd-mtk-eccci.h"

/* Dual SIM settings (see above), the same file lisbon-modem reads */
#define SIM_CONFIG_FILE  "/etc/lisbon/modem-sim"
/* Roles in effect (telefonkarte=, datenkarte=), written by lisbon-modem for the SIMs present */
#define SIM_ROLES_FILE   "/run/lisbon-modem/rollen"
/* Dual SIM: a SIM pulled out or pushed in; lisbon-mdinit then checks which slots have a card */
#define SIM_CHECK_FILE   "/run/lisbon-modem/karten-pruefen"
/* Messages routed directly to the host (+CMT, +CDS), set for each SIM:
 * nothing goes to a message storage the two SIMs might share */
#define CNMI_DUAL_SIM    "+CNMI=1,2,2,1,1"
/* Radio access per network mode (AT+ERAT=<rat>[,<preferred>]): 2G only, or 4G/3G/2G with LTE
 * preferred */
#define ERAT_2G          "0"
#define ERAT_4G          "6,4"

/* Attach APN per SIM, set with the initial EPS bearer settings (see "Attach
 * APN and APN table"): a key file with one group per SIM (ICCID) and the keys
 * apn, protocol (IP|IPV6|IPV4V6), user and auth (APN table authtype),
 * readable by root only. */
#define APN_STORE_FILE   "/var/lib/lisbon-modem/attach-apn"
/* PDN type of the attach without settings for the SIM */
#define APN_DEFAULT_PROT "IPV4V6"
/* Radio technologies an APN is for, in the APN table: all. The internet is not for WLAN (bit 17, IWLAN): with Wi-Fi calling the
 * modem would try to move its PDN there every second, in vain, and wake the phone each time. */
#define PS_ANY_BEARER    "2147483647"
#define PS_NOT_WLAN      "2147352575"
/* The SMS part of the modem answers ERROR for some seconds after READY */
#define SMS_READY_TRIES    15
#define SMS_READY_INTERVAL 2 /* seconds */

#define PDN_ACT_REGEX "\\r\\n\\+CGEV:\\s*ME PDN ACT\\s*(\\d+)([^\\r\\n]*)\\r\\n"
/* +EIF: <id>, ifup, <type>, ... / +EIF: <id>, mtu, <mtu> / +EIF: <id>, ifdown, <cause> */
/* Speech codec (+EVOCD), speech on/off (+ESPEECH) and ciphering (+ECIPH) reports of the call set-up below. Not used
 * here. Without a handler the serial port treats these lines as the reply to the command in flight. */
/* The call indicator can also be at the start of the response buffer, where the
 * generic +CIEV handler requires a leading CRLF. Keep the preceding delimiter
 * for the AT reply, and leave other (e.g. signal quality) indicators alone. */
#define IGNORED_URC_REGEX "\\r\\n\\+(?:EVOCD|ESPEECH|ECIPH):[^\\r\\n]*\\r\\n" \
                          "|(?:^|(?<=\\r\\n))\\+CIEV:[ \\t]*5[ \\t]*,[ \\t]*[01][ \\t]*\\r\\n"
/* Emergency numbers of the network: +CEN1: begins a list, +CEN2: <category>,<number> for each. The modem
 * keeps the list and prints it for AT+CEN?; with AT+CEN=1, which this plugin does not send, at every change too. The line
 * end is left: the next line may need it as its beginning. */
#define CEN_REGEX "\\r\\n\\+CEN([12]):([^\\r\\n]*)(?=\\r\\n)"
/* Call progress: +ECPI: <id>,<type>,<rest> (see "Call progress" below) */
#define ECPI_REGEX "\\r\\n\\+ECPI:\\s*(\\d+)\\s*,\\s*(\\d+)\\s*(?:,([^\\r\\n]*))?\\r\\n"
/* Incoming call waiting for approval: +EAIC: <id>,<rest> (see "Incoming call approval" below) */
#define EAIC_REGEX "\\r\\n\\+EAIC:\\s*(\\d+)\\s*,([^\\r\\n]*)\\r\\n"
/* Hanging up one call: the modem answers AT+CHLD=1<id> only once the call is released, which takes
 * longer than ModemManager's 2 s while the call is still being set up after the fallback to 2G */
#define HANGUP_TIMEOUT 60 /* seconds */
/* Waiting call: +CCWA: "<number>",<type>,<class> (see "Voice: messages without the call id" below). The number is
 * quoted, unlike the first field in the reply to the query of the service */
#define CCWA_REGEX "\\r\\n\\+CCWA:[ \\t]*\"[^\"\\r\\n]*\"[ \\t]*,[^\\r\\n]*\\r\\n"
/* the result codes ModemManager watches during a call: exactly its expression, to take the place of its handler */
#define CALL_END_REGEX "\\r\\n(NO CARRIER|BUSY|NO ANSWER|NO DIALTONE)(\\r)?\\r\\n$"
/* The same on the URC channel, where nothing is dialled and more can follow in the same piece */
#define CALL_END_URC_REGEX "\\r\\n(NO CARRIER|BUSY|NO ANSWER|NO DIALTONE)\\r\\n"
#define EIF_REGEX "\\r\\n\\+EIF:\\s*(\\d+)\\s*,\\s*(ifup|ifdown|mtu)\\s*(?:,\\s*(\\d+))?([^\\r\\n]*)\\r\\n"
/* SIM slot reports (see "SIM hot swap" below): +ESIMS: <SIM present>,<cause> */
#define ESIMS_REGEX "\\r\\n\\+ESIMS:\\s*(\\d+)\\s*,\\s*(\\d+)\\s*\\r\\n"
/* SIM state reports the modem sends while a SIM starts up (also after a hot plug); the SIM part of
 * ModemManager reads what it needs by itself. Without a handler the serial port treats them as the
 * reply to the command in flight. */
/* Operator settings the modem picked for the SIM: +ESBPID: <x>,<id> (and, with AT+EDSBP=2,
 * +EDSBP: <id>,<1 switching|0 done>) */
#define SBP_REGEX "\\r\\n\\+(ESBPID|EDSBP):\\s*([^\\r\\n]*)\\r\\n"
/* Text of the network (see "USSD and service codes" below): +CUSD: <status>[,"<text>",<dcs>]. The text can have line
 * breaks and quotation marks. */
#define CUSD_REGEX "\\r\\n\\+CUSD:[ \\t]*(\\d)[ \\t]*(?:,[ \\t]*\"((?s:.*?))\"[ \\t]*,[ \\t]*(\\d+)[ \\t]*)?\\r\\n"
/* Reply to *#30#, +CLIP: <n>,<m>; an incoming call has the number in quotation marks there */
#define CLIP_REPLY_REGEX "\\r\\n\\+CLIP:[ \\t]*(\\d)[ \\t]*,[ \\t]*(\\d)[ \\t]*\\r\\n"
#define SIM_URC_REGEX "\\r\\n\\+(?:EUSIM|ESIMIND|EIND|ESIMECC|ESMLSTATUS):[^\\r\\n]*\\r\\n"

static void iface_modem_init                      (MMIfaceModemInterface                   *iface);
static void iface_modem_3gpp_init                 (MMIfaceModem3gppInterface               *iface);
static void iface_modem_3gpp_profile_manager_init (MMIfaceModem3gppProfileManagerInterface *iface);
static void iface_modem_3gpp_ussd_init            (MMIfaceModem3gppUssdInterface           *iface);
static void iface_modem_messaging_init            (MMIfaceModemMessagingInterface          *iface);
static void iface_modem_voice_init                (MMIfaceModemVoiceInterface              *iface);
static void sbp_received (MMPortSerialAt *port, GMatchInfo *match_info, MMBroadbandModemMtkEccci *self);

static MMIfaceModemInterface          *iface_modem_parent;
static MMIfaceModem3gppInterface      *iface_modem_3gpp_parent;
static MMIfaceModemMessagingInterface *iface_modem_messaging_parent;
static MMIfaceModemVoiceInterface     *iface_modem_voice_parent;

struct _MMBroadbandModemMtkEccciPrivate {
    /* dual SIM: slot of the SIM of this modem object (1, 2); 0: single SIM */
    guint   sim;
    /* dual SIM, data SIM only: the network channels shared by both SIMs (see
     * "Network channels"), owned by the port table of the modem; NULL: none */
    MMPortSerialAt *nw_urc;
    MMPortSerialAt *nw_cmd;

    GRegex *pdn_act_regex;
    gint    pdn_act_aid;

    /* last interface the modem brought up (+EIF ifup) and not yet taken
     * by a bearer or brought down again; -1: none */
    GRegex *eif_regex;
    GRegex *ignored_urc_regex;
    GRegex *cen_regex;
    GRegex *ecpi_regex;
    GRegex *eaic_regex;
    GRegex *ccwa_regex;
    GRegex *call_end_regex;
    GRegex *call_end_urc_regex;
    GRegex *cmt_regex;
    GRegex *esims_regex;
    /* URC channel kept open for the slot reports while the modem is not enabled */
    MMPortSerialAt *esims_port;
    GRegex *sim_urc_regex;
    GRegex *sbp_regex;
    /* a SIM event was handed to ModemManager (the modem object is going away) */
    gboolean sim_event_sent;
    /* the registration on 2G after the modem start was done (or tried) */
    gboolean two_g_done;
    /* the radio stayed on when this object took the modem: PDNs may still be active;
     * for IMS on its own, each PDN has to be released */
    gboolean pdn_inherited;
    gboolean pdn_inherited_ims;
    gint    eif_id;
    /* all interfaces brought up and not yet taken (EifReport), see "+EIF
     * interface reports" */
    GList  *eif_reports;
    /* outgoing calls (bit = call id) the network plays in-band tones for */
    guint   inband_calls;
    /* counts the progress reports that change the call list, see "Voice: call list" */
    guint   call_changes;
    /* the call list was read at least once, see voice_adopt_running_calls() */
    gboolean call_list_known;
    /* a command for two calls (AT+CHLD=1/2) is under way */
    gboolean call_command_busy;
    /* pending comparison of the calls with the modem */
    guint   call_sync_id;
    guint   eif_type;
    guint   eif_mtu;

    /* attach APN as loaded at the last power-up (NULL: not yet) and the
     * additional APN table entries (NULL: none) */
    gchar   *ia_apn;
    gchar   *ia_protocol;
    gboolean table_loaded;
    MMMtkEccciApnEntry *table_extra;
    MMMtkEccciApnEntry *table_ims;
    /* a write of the table did not succeed: the next bearer writes it again */
    gboolean table_dirty;
    /* the bearer writing the table, not a reference; NULL: none */
    gpointer table_writer;

    /* codes from the dial pad (see "USSD and service codes"): the request the caller waits for, the timer for the
     * reply of the network, and the channel a service code occupies until the modem answers it */
    GRegex         *cusd_regex;
    GRegex         *clip_reply_regex;
    GTask          *ussd_task;
    guint           ussd_timer;
    MMPortSerialAt *ussd_port;
};

G_DEFINE_TYPE_EXTENDED (MMBroadbandModemMtkEccci, mm_broadband_modem_mtk_eccci, MM_TYPE_BROADBAND_MODEM, 0,
                        G_ADD_PRIVATE (MMBroadbandModemMtkEccci)
                        G_IMPLEMENT_INTERFACE (MM_TYPE_IFACE_MODEM, iface_modem_init)
                        G_IMPLEMENT_INTERFACE (MM_TYPE_IFACE_MODEM_3GPP, iface_modem_3gpp_init)
                        G_IMPLEMENT_INTERFACE (MM_TYPE_IFACE_MODEM_3GPP_PROFILE_MANAGER, iface_modem_3gpp_profile_manager_init)
                        G_IMPLEMENT_INTERFACE (MM_TYPE_IFACE_MODEM_3GPP_USSD, iface_modem_3gpp_ussd_init)
                        G_IMPLEMENT_INTERFACE (MM_TYPE_IFACE_MODEM_MESSAGING, iface_modem_messaging_init)
                        G_IMPLEMENT_INTERFACE (MM_TYPE_IFACE_MODEM_VOICE, iface_modem_voice_init)
                        G_IMPLEMENT_INTERFACE (MM_TYPE_IFACE_MODEM_IMS, mm_ims_mtk_eccci_iface_init))

/*****************************************************************************/
/* The modem objects of both SIMs
 *
 * The net ports and the network channels belong to the modem object of the
 * data SIM, also those a PDN for IMS of the other SIM gets: its bearer finds
 * them here. Nothing is moved between the objects: which SIM has the data
 * role stays a decision of the system service. */

static GList *modem_objects; /* not references, from new() to dispose() */

/* An IMS bearer was connected since the start: from then on two PDNs can be
 * set up at the same time, and every bearer proves which reports are its own.
 * Without one nothing changes in the commands of the internet bearer. */
static gboolean ims_used;

void
mm_broadband_modem_mtk_eccci_set_ims_used (void)
{
    ims_used = TRUE;
}

gboolean
mm_broadband_modem_mtk_eccci_get_ims_used (void)
{
    return ims_used;
}

void
mm_broadband_modem_mtk_eccci_foreach_bearer (MMBroadbandModemMtkEccci *only,
                                             MMBearerListForeachFunc   func,
                                             gpointer                  user_data)
{
    GList *l;

    for (l = modem_objects; l; l = g_list_next (l)) {
        g_autoptr(MMBearerList) list = NULL;

        if (only && l->data != only)
            continue;
        g_object_get (l->data, MM_IFACE_MODEM_BEARER_LIST, &list, NULL);
        if (list)
            mm_bearer_list_foreach (list, func, user_data);
    }
}

MMPort *
mm_broadband_modem_mtk_eccci_peek_net_port (MMBroadbandModemMtkEccci *self,
                                            const gchar              *name)
{
    MMPort *port;
    GList  *l;

    port = mm_base_modem_peek_port (MM_BASE_MODEM (self), name);
    for (l = modem_objects; l && !port; l = g_list_next (l))
        port = mm_base_modem_peek_port (MM_BASE_MODEM (l->data), name);
    return (port && mm_port_get_port_type (port) == MM_PORT_TYPE_NET) ? port : NULL;
}

/*****************************************************************************/
/* Dual SIM settings */

/* value of "<key>=<value>" in a settings file (the last line wins), NULL if not set */
static gchar *
sim_file_get (const gchar *path,
              const gchar *key)
{
    g_autofree gchar  *contents = NULL;
    g_auto(GStrv)      lines = NULL;
    gchar             *value = NULL;
    guint              i;

    if (!g_file_get_contents (path, &contents, NULL, NULL))
        return NULL;
    lines = g_strsplit (contents, "\n", -1);
    for (i = 0; lines[i]; i++) {
        gchar *l = lines[i];
        gchar *eq;
        gchar *hash;

        if ((hash = strchr (l, '#')))
            *hash = '\0';
        if (!(eq = strchr (l, '=')))
            continue;
        *eq = '\0';
        if (!g_str_equal (g_strstrip (l), key))
            continue;
        g_free (value);
        value = g_strdup (g_strstrip (eq + 1));
    }
    return value;
}

static gchar *
sim_config_get (const gchar *key)
{
    return sim_file_get (SIM_CONFIG_FILE, key);
}

/* a role (telefonkarte, datenkarte): as in effect for the SIMs present, else as configured */
static gchar *
sim_role_get (const gchar *key)
{
    gchar *v = sim_file_get (SIM_ROLES_FILE, key);

    return v ? v : sim_config_get (key);
}

guint
mm_broadband_modem_mtk_eccci_phone_sim (void)
{
    g_autofree gchar *v = sim_role_get ("telefonkarte");

    /* default: slot 2 for calls, so that data stays on slot 1 as in single SIM mode */
    return (v && g_str_equal (v, "1")) ? 1 : 2;
}

static gboolean
is_phone_sim (MMBroadbandModemMtkEccci *self)
{
    return self->priv->sim == mm_broadband_modem_mtk_eccci_phone_sim ();
}

/* the data SIM: datenkarte=1|2, by default the one that is not the phone SIM */
guint
mm_broadband_modem_mtk_eccci_data_sim (void)
{
    g_autofree gchar *v = sim_role_get ("datenkarte");

    if (v && (g_str_equal (v, "1") || g_str_equal (v, "2")))
        return (guint) atoi (v);
    return 3 - mm_broadband_modem_mtk_eccci_phone_sim ();
}

static guint
data_sim (void)
{
    return mm_broadband_modem_mtk_eccci_data_sim ();
}

/* the phone SIM unless it is the data SIM: mobile data needs the radio access of the data SIM */
static gboolean
is_phone_only_sim (MMBroadbandModemMtkEccci *self)
{
    return is_phone_sim (self) && self->priv->sim != data_sim ();
}

/* AT+ERAT value for the network mode of this SIM: netz_telefonkarte for a phone SIM that is not
 * the data SIM (default 4G; 2g-einmal: 4G after one registration on 2G, see two_g_needed(); 2g: 2G only),
 * netz_datenkarte for the data SIM and every other SIM (default 4G) */
static const gchar *
sim_erat (MMBroadbandModemMtkEccci *self)
{
    g_autofree gchar *v = NULL;
    gboolean          phone = is_phone_only_sim (self);

    v = sim_config_get (phone ? "netz_telefonkarte" : "netz_datenkarte");
    if (v && g_ascii_strcasecmp (v, "2g") == 0)
        return ERAT_2G;
    if (v && (g_ascii_strcasecmp (v, "4g") == 0 || (phone && g_ascii_strcasecmp (v, "2g-einmal") == 0)))
        return ERAT_4G;
    return ERAT_4G;
}

/* netz_telefonkarte=2g-einmal: the phone SIM registers on 2G once per modem object */
static gboolean
sim_two_g_once (MMBroadbandModemMtkEccci *self)
{
    g_autofree gchar *v = NULL;

    if (!self->priv->sim || !is_phone_only_sim (self))
        return FALSE;
    v = sim_config_get ("netz_telefonkarte");
    return v && g_ascii_strcasecmp (v, "2g-einmal") == 0;
}

/* unsolicited message handler on the primary and (dual SIM: URC channel) secondary AT port */
static void
add_urc_handler (MMBroadbandModemMtkEccci       *self,
                 GRegex                         *regex,
                 MMPortSerialAtUnsolicitedMsgFn  callback)
{
    MMPortSerialAt *ports[2];
    guint           i;

    ports[0] = mm_base_modem_peek_port_primary (MM_BASE_MODEM (self));
    ports[1] = mm_base_modem_peek_port_secondary (MM_BASE_MODEM (self));
    for (i = 0; i < 2; i++)
        if (ports[i])
            mm_port_serial_at_add_unsolicited_msg_handler (ports[i], regex, callback,
                                                           callback ? self : NULL, NULL);
}

/*****************************************************************************/
/* +CGEV: ME PDN ACT capture */

static void
pdn_act_received (MMPortSerialAt           *port,
                  GMatchInfo               *match_info,
                  MMBroadbandModemMtkEccci *self)
{
    g_autofree gchar *rest = NULL;
    guint             aid = 0;

    if (!mm_get_uint_from_match_info (match_info, 1, &aid))
        return;
    rest = g_match_info_fetch (match_info, 2);
    mm_obj_dbg (self, "+CGEV: ME PDN ACT %u%s", aid, rest ? rest : "");
    self->priv->pdn_act_aid = (gint) aid;
}

void
mm_broadband_modem_mtk_eccci_pdn_act_watch (MMBroadbandModemMtkEccci *self,
                                            MMPortSerialAt           *port)
{
    MMPortSerialAt *secondary;

    /* Handlers are matched by pattern: adding it again only replaces the
     * callback in place. The first call happens after enabling, so the
     * handler sits in front of the generic +CGEV one. Dual SIM: the report
     * comes on the URC channel (secondary port). */
    mm_port_serial_at_add_unsolicited_msg_handler (port,
                                                   self->priv->pdn_act_regex,
                                                   (MMPortSerialAtUnsolicitedMsgFn) pdn_act_received,
                                                   self,
                                                   NULL);
    secondary = mm_base_modem_peek_port_secondary (MM_BASE_MODEM (self));
    if (self->priv->sim && secondary && secondary != port)
        mm_port_serial_at_add_unsolicited_msg_handler (secondary,
                                                       self->priv->pdn_act_regex,
                                                       (MMPortSerialAtUnsolicitedMsgFn) pdn_act_received,
                                                       self,
                                                       NULL);
    self->priv->pdn_act_aid = -1;
}

gint
mm_broadband_modem_mtk_eccci_pdn_act_take (MMBroadbandModemMtkEccci *self)
{
    gint aid = self->priv->pdn_act_aid;

    self->priv->pdn_act_aid = -1;
    return aid;
}

gboolean
mm_broadband_modem_mtk_eccci_get_pdn_inherited (MMBroadbandModemMtkEccci *self,
                                                gboolean                  ims)
{
    return ims ? self->priv->pdn_inherited_ims : self->priv->pdn_inherited;
}

void
mm_broadband_modem_mtk_eccci_set_pdn_inherited (MMBroadbandModemMtkEccci *self,
                                                gboolean                  ims,
                                                gboolean                  inherited)
{
    if (ims)
        self->priv->pdn_inherited_ims = inherited;
    else
        self->priv->pdn_inherited = inherited;
}

/*****************************************************************************/
/* +EIF interface reports
 *
 * Usually the modem names the interface of a new PDN in the reply to
 * AT+EAPNACT=1. When the PDN of the attach is reused (seen with an IPv4v6
 * attach APN), the report came before and outside of any command. The
 * handler is installed with the ports, so both cases end up here; it also
 * removes the lines from command responses. "ifdown" for the interface of a
 * connected bearer means its PDN is gone (deactivated by the network or from
 * another channel): the bearer is disconnected.
 *
 * The reports name neither the SIM nor the PDN, and both SIMs share one
 * channel and one pool of interfaces. With an IMS bearer around the last
 * report can be the one of another PDN, so then the reports are told apart
 * (see "Which report belongs to a PDN"), and an "ifdown" is looked up in the
 * bearers of both SIMs. */

typedef struct {
    gint   id;
    guint  type;
    guint  mtu;
    gchar *v4;
    gchar *v6;
    guint  during[3]; /* for each SIM: number of the activation that ran, else of the last one */
} EifReport;

/* AT+EAPNACT=1 of each SIM (0: single SIM), given to the queue and answered; goes on with a new modem object */
static guint activations_queued[3];
static guint activations_answered[3];

static void
eif_report_free (EifReport *report)
{
    g_free (report->v4);
    g_free (report->v6);
    g_free (report);
}

/* same_interface: also older reports for the same ccmni, it carries one PDN at a time */
static void
eif_report_drop (MMBroadbandModemMtkEccci *self,
                 gint                      id,
                 gboolean                  same_interface)
{
    GList *l, *next;

    for (l = self->priv->eif_reports; l; l = next) {
        EifReport *report = l->data;

        next = g_list_next (l);
        if (report->id != id && !(same_interface && report->id % 100 == id % 100))
            continue;
        eif_report_free (report);
        self->priv->eif_reports = g_list_delete_link (self->priv->eif_reports, l);
    }
}

static EifReport *
eif_report_find (MMBroadbandModemMtkEccci *self,
                 gint                      id)
{
    GList *l;

    for (l = self->priv->eif_reports; l; l = g_list_next (l))
        if (((EifReport *) l->data)->id == id)
            return l->data;
    return NULL;
}

/* A bearer has it now */
static void
eif_report_taken (gint id)
{
    GList *l;

    for (l = modem_objects; l; l = g_list_next (l)) {
        MMBroadbandModemMtkEccci *modem = l->data;

        if (modem->priv->eif_id == id)
            modem->priv->eif_id = -1;
        eif_report_drop (modem, id, FALSE);
    }
}

typedef struct {
    gint     id;
    gboolean owned;
} EifIfdownContext;

static void
bearer_eif_ifdown (MMBaseBearer     *bearer,
                   EifIfdownContext *ctx)
{
    if (MM_IS_BROADBAND_BEARER_MTK_ECCCI (bearer) &&
        mm_broadband_bearer_mtk_eccci_eif_ifdown (MM_BROADBAND_BEARER_MTK_ECCCI (bearer), ctx->id))
        ctx->owned = TRUE;
}

static void
eif_received (MMPortSerialAt           *port,
              GMatchInfo               *match_info,
              MMBroadbandModemMtkEccci *self)
{
    g_autofree gchar *what = NULL;
    guint             id = 0;
    guint             val = 0;
    gboolean          has_val;

    if (!mm_get_uint_from_match_info (match_info, 1, &id))
        return;
    what = g_match_info_fetch (match_info, 2);
    has_val = mm_get_uint_from_match_info (match_info, 3, &val);
    mm_obj_dbg (self, "+EIF: %u, %s%s%u", id, what, has_val ? ", " : "", has_val ? val : 0);

    if (id > G_MAXINT)
        return;

    if (g_str_equal (what, "ifup")) {
        g_autofree gchar *rest = g_match_info_fetch (match_info, 4);
        EifReport        *report = g_new0 (EifReport, 1);
        guint             sim;

        report->id = (gint) id;
        report->type = has_val ? val : 0;
        if (rest)
            mm_mtk_eccci_parse_eif_addresses (rest, &report->v4, &report->v6);
        for (sim = 0; sim < G_N_ELEMENTS (report->during); sim++)
            report->during[sim] = MIN (activations_answered[sim] + 1, activations_queued[sim]);
        eif_report_drop (self, (gint) id, TRUE);
        self->priv->eif_reports = g_list_append (self->priv->eif_reports, report);

        self->priv->eif_id = (gint) id;
        self->priv->eif_type = has_val ? val : 0;
        self->priv->eif_mtu = 0;
    } else if (g_str_equal (what, "mtu")) {
        EifReport *report = eif_report_find (self, (gint) id);

        if (report && has_val)
            report->mtu = val;
        if (self->priv->eif_id == (gint) id && has_val)
            self->priv->eif_mtu = val;
    } else {
        EifIfdownContext ctx = { (gint) id, FALSE };

        /* ifdown */
        eif_report_drop (self, (gint) id, FALSE);
        if (self->priv->eif_id == (gint) id)
            self->priv->eif_id = -1;
        mm_broadband_modem_mtk_eccci_foreach_bearer (NULL, (MMBearerListForeachFunc) bearer_eif_ifdown, &ctx);
        /* The interface of a PDN no bearer knows, e.g. one set up before
         * ModemManager started: confirmed as down all the same, else the
         * modem keeps its interface in use and moves the next PDNs to
         * ccmni interfaces further up. */
        if (!ctx.owned) {
            g_autofree gchar *cmd = NULL;
            MMPortSerialAt   *at;

            at = self->priv->nw_cmd ? self->priv->nw_cmd : mm_base_modem_peek_port_primary (MM_BASE_MODEM (self));
            if (at) {
                mm_obj_msg (self, "interface %u of an unknown PDN went down: confirmed", id);
                cmd = g_strdup_printf ("+EIF=%u,\"ifst\",\"down\",0", id);
                mm_base_modem_at_command_full (MM_BASE_MODEM (self), MM_IFACE_PORT_AT (at), cmd, 5,
                                               FALSE, FALSE, NULL, NULL, NULL);
            }
        }
    }
}

gboolean
mm_broadband_modem_mtk_eccci_eif_take (MMBroadbandModemMtkEccci *self,
                                       gint                     *id,
                                       guint                    *type,
                                       guint                    *mtu)
{
    if (self->priv->eif_id < 0)
        return FALSE;
    *id = self->priv->eif_id;
    *type = self->priv->eif_type;
    *mtu = self->priv->eif_mtu;
    eif_report_drop (self, self->priv->eif_id, FALSE);
    self->priv->eif_id = -1;
    return TRUE;
}

/* Which report belongs to a PDN
 *
 * The addresses alone do not tell: networks give all PDNs of a SIM the same
 * IPv6 interface identifier (seen with internet and IMS), and before the
 * first router advertisement nothing else of an IPv6 address is known. So,
 * among the reports with the addresses of the PDN:
 *
 *   - the report has exactly the IP families of the PDN,
 *   - it came during the activation of the PDN: activations of a SIM run one
 *     after the other, in the order they are given to the queue, and the
 *     modem reports the interface before it answers,
 *   - an older one is for a PDN that was active before (reused attach PDN),
 *     not for IMS.
 *
 * A late report can still fit two PDNs that are being set up. It is not
 * guessed whose it is: the bearer for IMS gives way and releases its PDN, the
 * modem takes that interface down, and what is left is for the other one. */

struct _MMMtkEccciActivation {
    guint     sim;
    guint     number;
    gboolean  ims;
    gboolean  known;    /* the addresses */
    gchar    *v4;
    gchar    *v6;
};

static GList *activations; /* without an interface so far, of both SIMs */

MMMtkEccciActivation *
mm_broadband_modem_mtk_eccci_activation_new (MMBroadbandModemMtkEccci *self,
                                             gboolean                  ims)
{
    MMMtkEccciActivation *activation = g_new0 (MMMtkEccciActivation, 1);

    activation->sim = self->priv->sim;
    activation->number = ++activations_queued[self->priv->sim];
    activation->ims = ims;
    activations = g_list_append (activations, activation);
    return activation;
}

static gboolean
activation_answered_cb (gpointer sim)
{
    activations_answered[GPOINTER_TO_UINT (sim)]++;
    return G_SOURCE_REMOVE;
}

/* A report that came before the answer, but on the other channel, may still be waiting to be read: it is first */
void
mm_broadband_modem_mtk_eccci_activation_answered (MMMtkEccciActivation *activation)
{
    g_idle_add (activation_answered_cb, GUINT_TO_POINTER (activation->sim));
}

void
mm_broadband_modem_mtk_eccci_activation_free (MMMtkEccciActivation *activation)
{
    activations = g_list_remove (activations, activation);
    g_free (activation->v4);
    g_free (activation->v6);
    g_free (activation);
}

static gboolean
eif_report_fits (EifReport   *report,
                 const gchar *v4,
                 const gchar *v6)
{
    return !report->v4 == !v4 && !report->v6 == !v6 &&
           mm_mtk_eccci_compare_addresses (report->v4, report->v6, v4, v6) == MM_MTK_ECCCI_ADDRESSES_SAME;
}

/* The activation can still be waiting for this report */
static gboolean
activation_may_want (MMMtkEccciActivation *activation,
                     EifReport            *report)
{
    return !activation->known || eif_report_fits (report, activation->v4, activation->v6);
}

static gboolean
activation_has_report (MMMtkEccciActivation *activation)
{
    GList *l, *r;

    for (l = modem_objects; l; l = g_list_next (l))
        for (r = MM_BROADBAND_MODEM_MTK_ECCCI (l->data)->priv->eif_reports; r; r = g_list_next (r))
            if (((EifReport *) r->data)->during[activation->sim] == activation->number &&
                activation_may_want (activation, r->data))
                return TRUE;
    return FALSE;
}

/* The activation of the same SIM a report came in, if that one still waits */
static MMMtkEccciActivation *
eif_report_holder (EifReport            *report,
                   MMMtkEccciActivation *activation)
{
    GList *l;

    for (l = activations; l; l = g_list_next (l)) {
        MMMtkEccciActivation *other = l->data;

        if (other != activation && other->sim == activation->sim &&
            other->number == report->during[activation->sim] && activation_may_want (other, report))
            return other;
    }
    return NULL;
}

MMMtkEccciEif
mm_broadband_modem_mtk_eccci_eif_take_matching (MMMtkEccciActivation *activation,
                                                const gchar          *v4,
                                                const gchar          *v6,
                                                gboolean              complete,
                                                gboolean              last,
                                                gint                 *id,
                                                guint                *type,
                                                guint                *mtu)
{
    EifReport            *own = NULL, *late = NULL, *older = NULL, *partly = NULL, *found;
    MMMtkEccciActivation *later = NULL; /* has a report that fits here, too */
    guint                 n_own = 0, n_late = 0, n_older = 0, n_partly = 0;
    GList                *l, *r;

    g_free (activation->v4);
    g_free (activation->v6);
    activation->v4 = g_strdup (v4);
    activation->v6 = g_strdup (v6);
    activation->known = complete;

    for (l = modem_objects; l; l = g_list_next (l)) {
        for (r = MM_BROADBAND_MODEM_MTK_ECCCI (l->data)->priv->eif_reports; r; r = g_list_next (r)) {
            EifReport            *report = r->data;
            MMMtkEccciActivation *holder;
            guint                 during = report->during[activation->sim];

            if (mm_mtk_eccci_compare_addresses (report->v4, report->v6, v4, v6) != MM_MTK_ECCCI_ADDRESSES_SAME)
                continue;
            if (!eif_report_fits (report, v4, v6)) {
                partly = report;
                n_partly++;
            } else if (during == activation->number) {
                own = report;
                n_own++;
            } else if ((holder = eif_report_holder (report, activation))) {
                if (during > activation->number)
                    later = holder;
            } else if (during > activation->number) {
                late = report;
                n_late++;
            } else {
                older = report;
                n_older++;
            }
        }
    }

    /* the reply to AT+CGCONTRDP can lack a family */
    if (!complete && (n_partly || later || n_own + n_late + n_older > 1))
        return MM_MTK_ECCCI_EIF_INCOMPLETE;

    if (own) {
        if (n_own > 1)
            return MM_MTK_ECCCI_EIF_SHARED;
        for (l = activations; l; l = g_list_next (l)) {
            MMMtkEccciActivation *other = l->data;

            if (other == activation || !activation_may_want (other, own))
                continue;
            if (other->sim != activation->sim) {
                if (other->known && own->during[other->sim] == other->number)
                    return MM_MTK_ECCCI_EIF_SHARED;
            } else if (other->number < activation->number && !activation_has_report (other))
                /* the one before got none so far, this one can be its */
                return other->known ? MM_MTK_ECCCI_EIF_SHARED : MM_MTK_ECCCI_EIF_NONE;
        }
        found = own;
    } else if (n_late > 1 || (late && later))
        return MM_MTK_ECCCI_EIF_SHARED;
    else if (late)
        found = late;
    else if (later)
        return later->known ? MM_MTK_ECCCI_EIF_SHARED : MM_MTK_ECCCI_EIF_NONE;
    else if (n_older > 1)
        return MM_MTK_ECCCI_EIF_SHARED;
    else if (older && (!activation->ims || last))
        found = older;
    else if (n_partly == 1 && !older && !activations->next)
        /* nobody else is waiting */
        found = partly;
    else
        return MM_MTK_ECCCI_EIF_NONE;

    *id = found->id;
    *type = found->type;
    *mtu = found->mtu;
    eif_report_taken (found->id);
    return MM_MTK_ECCCI_EIF_TAKEN;
}

/* The report for a net device the driver has named */
void
mm_broadband_modem_mtk_eccci_eif_take_netif (gint   netif,
                                             gint  *id,
                                             guint *type,
                                             guint *mtu)
{
    GList *l, *r;

    for (l = modem_objects; l; l = g_list_next (l)) {
        for (r = MM_BROADBAND_MODEM_MTK_ECCCI (l->data)->priv->eif_reports; r; r = g_list_next (r)) {
            EifReport *report = r->data;

            if (report->id % 100 != netif)
                continue;
            *id = report->id;
            *type = report->type;
            *mtu = report->mtu;
            eif_report_taken (report->id);
            return;
        }
    }
}

/*****************************************************************************/
/* IMS registration (+CIREG), read only
 *
 * One query on the command channel of the SIM, in the queue of all other
 * commands. Reports (AT+CIREG=<n>) are not switched on here, and nothing calls
 * this by itself. */

gboolean
mm_broadband_modem_mtk_eccci_load_ims_registration_finish (MMBroadbandModemMtkEccci  *self,
                                                           GAsyncResult              *res,
                                                           MMMtkEccciIms             *registered,
                                                           MMMtkEccciIms             *voice,
                                                           GError                   **error)
{
    g_autofree gchar *response = NULL;

    *registered = MM_MTK_ECCCI_IMS_UNKNOWN;
    *voice = MM_MTK_ECCCI_IMS_UNKNOWN;
    response = g_task_propagate_pointer (G_TASK (res), error);
    return response && mm_mtk_eccci_parse_cireg_response (response, registered, voice, error);
}

static void
cireg_ready (MMBaseModem  *modem,
             GAsyncResult *res,
             GTask        *task)
{
    const gchar *response;
    GError      *error = NULL;

    response = mm_base_modem_at_command_full_finish (modem, res, &error);
    if (!response)
        g_task_return_error (task, error);
    else
        g_task_return_pointer (task, g_strdup (response), g_free);
    g_object_unref (task);
}

void
mm_broadband_modem_mtk_eccci_load_ims_registration (MMBroadbandModemMtkEccci *self,
                                                    GAsyncReadyCallback       callback,
                                                    gpointer                  user_data)
{
    MMPortSerialAt *primary = mm_base_modem_peek_port_primary (MM_BASE_MODEM (self));
    GTask          *task = g_task_new (self, NULL, callback, user_data);

    if (!primary) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "primary port gone");
        g_object_unref (task);
        return;
    }
    mm_base_modem_at_command_full (MM_BASE_MODEM (self), MM_IFACE_PORT_AT (primary), "+CIREG?", 5,
                                   FALSE, FALSE, NULL, (GAsyncReadyCallback) cireg_ready, task);
}

/*****************************************************************************/
/* Call progress (+ECPI)
 *
 * The modem reports the progress of every call as
 *   +ECPI: <id>,<type>,<ibt>,<tch>,<dir>,<mode>,"<number>",<toa>,"<pau>"[,<cause>]
 * (dir 0 outgoing, 1 incoming; cause = 3GPP TS 24.008 call control cause).
 * After a modem start only some types come (130 at ATD, 133 at the end);
 * AT+ECPI=4294967295 turns on all of them, see
 * voice_enable_unsolicited_events(). Types used here (130, 133 and the
 * end-of-call types seen on the device, the others not yet):
 *   0   call set-up from the network (incoming call)
 *   2   alerting (the remote party rings)
 *   5   progress; with <ibt> 1 the network plays its own tones in the
 *       call (in-band information, usually the ringing tone instead of an
 *       alerting message)
 *   6   connected
 *   130 outgoing call got its id
 *   131 held, 132 active
 *   133 disconnected, with cause (sent once the call is gone; the modem
 *       keeps the id over its own repeated set-up attempts)
 * The rest (1 disconnect, 3 call proceeding, 4 sync, 129 all calls gone,
 * 134 disconnecting) is only logged. Without a handler the serial port
 * treats these lines as the reply to the command in flight, e.g. ATA then
 * failed with "Unhandled response '+ECPI: ...'".
 *
 * Many networks answer an outgoing call that fell back to 2G with "progress,
 * in-band information" (type 5, <ibt> 1) and never send an alerting message:
 * the remote party rings, but +CLCC keeps reporting the call as dialing.
 * The network's ringing tone is heard in the call. Here an outgoing call still dialing goes to ringing-out on it, and
 * the +CLCC polling keeps it there, so the call application shows the
 * remote party ringing as with an alerting message. */

#define ECPI_SETUP        0
#define ECPI_ALERT        2
#define ECPI_PROGRESS     5
#define ECPI_CONNECTED    6
#define ECPI_ID_ASSIGNED  130
#define ECPI_HELD         131
#define ECPI_ACTIVE       132
#define ECPI_DISCONNECTED 133

/* Splits "a,b,"c,d",e" at the commas outside of quotes, quotes removed */
static GPtrArray *
ecpi_split (const gchar *rest)
{
    GPtrArray   *fields = g_ptr_array_new_with_free_func (g_free);
    GString     *cur = g_string_new (NULL);
    gboolean     quoted = FALSE;
    const gchar *p;

    for (p = rest ? rest : ""; *p; p++) {
        if (*p == '"')
            quoted = !quoted;
        else if (*p == ',' && !quoted) {
            g_ptr_array_add (fields, g_strstrip (g_string_free (cur, FALSE)));
            cur = g_string_new (NULL);
        } else
            g_string_append_c (cur, *p);
    }
    g_ptr_array_add (fields, g_strstrip (g_string_free (cur, FALSE)));
    return fields;
}

static gboolean
ecpi_field_uint (GPtrArray   *fields,
                 guint        i,
                 guint       *out)
{
    const gchar *s;

    if (i >= fields->len)
        return FALSE;
    s = g_ptr_array_index (fields, i);
    return (s && *s && mm_get_uint_from_str (s, out));
}

static MMCallStateReason
ecpi_cause_reason (guint cause)
{
    switch (cause) {
    case 16: /* normal call clearing */
    case 31: /* normal, unspecified */
        return MM_CALL_STATE_REASON_TERMINATED;
    case 17: /* user busy */
    case 21: /* call rejected */
        return MM_CALL_STATE_REASON_REFUSED_OR_BUSY;
    default:
        return MM_CALL_STATE_REASON_ERROR;
    }
}

static void
ecpi_find_held_or_active (MMBaseCall *call,
                          gboolean   *found)
{
    MMCallState state = mm_base_call_get_state (call);

    if (state == MM_CALL_STATE_ACTIVE || state == MM_CALL_STATE_HELD)
        *found = TRUE;
}

static void
ecpi_received (MMPortSerialAt           *port,
               GMatchInfo               *match_info,
               MMBroadbandModemMtkEccci *self)
{
    g_autoptr(GPtrArray)  fields = NULL;
    g_autoptr(MMCallList) list = NULL;
    g_autofree gchar     *rest = NULL;
    g_autofree gchar     *number = NULL;
    MMCallInfo            info = { 0 };
    MMBaseCall           *call;
    guint                 id = 0;
    guint                 type = 0;
    guint                 dir = 0;
    guint                 cause = 0;
    guint                 ibt = 0;
    guint                 toa = 0;
    gboolean              has_dir;
    gboolean              has_cause;

    if (!mm_get_uint_from_match_info (match_info, 1, &id) ||
        !mm_get_uint_from_match_info (match_info, 2, &type))
        return;
    rest = g_match_info_fetch (match_info, 3);
    fields = ecpi_split (rest);
    ecpi_field_uint (fields, 0, &ibt);
    has_dir = ecpi_field_uint (fields, 2, &dir);
    has_cause = ecpi_field_uint (fields, 7, &cause);
    /* the number comes without '+', the type of address (145) says it is international */
    if (fields->len > 4 && *(const gchar *) g_ptr_array_index (fields, 4)) {
        if (ecpi_field_uint (fields, 5, &toa))
            number = mm_voice_number_with_type (g_ptr_array_index (fields, 4), toa);
        else
            number = g_strdup (g_ptr_array_index (fields, 4));
    }

    if (type == ECPI_DISCONNECTED || type == ECPI_ALERT || type == ECPI_CONNECTED || type == ECPI_SETUP)
        mm_obj_info (self, "call %u progress: type %u, direction %s%s%u", id, type,
                     !has_dir ? "?" : (dir ? "incoming" : "outgoing"),
                     has_cause ? ", cause " : "", has_cause ? cause : 0);
    else
        mm_obj_dbg (self, "call %u progress: type %u, direction %s%s%u", id, type,
                    !has_dir ? "?" : (dir ? "incoming" : "outgoing"),
                    has_cause ? ", cause " : "", has_cause ? cause : 0);

    if (id == 0)
        return;
    if (id < 32 && type != ECPI_PROGRESS)
        self->priv->inband_calls &= ~(1u << id);

    if (type == ECPI_SETUP || type == ECPI_ALERT || type == ECPI_CONNECTED ||
        (type >= ECPI_ID_ASSIGNED && type <= ECPI_DISCONNECTED))
        self->priv->call_changes++;

    if (mm_ims_calls_mtk_eccci_progress (self, id, type, has_dir && dir == 1, number,
                                         has_cause ? ecpi_cause_reason (cause) : MM_CALL_STATE_REASON_UNKNOWN)) {
        /* for the call list, should the modem have gone on circuit switched already */
        if (type == ECPI_PROGRESS && ibt == 1 && has_dir && dir == 0 && id < 32)
            self->priv->inband_calls |= (1u << id);
        return;
    }

    g_object_get (self, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
    if (!list)
        return;

    info.index = id;
    switch (type) {
    case ECPI_SETUP:
        if (!has_dir || dir != 1)
            return;
        {
            gboolean busy = FALSE;

            mm_call_list_foreach (list, (MMCallListForeachFunc) ecpi_find_held_or_active, &busy);
            info.state = busy ? MM_CALL_STATE_WAITING : MM_CALL_STATE_RINGING_IN;
        }
        info.direction = MM_CALL_DIRECTION_INCOMING;
        info.number = number;
        break;
    case ECPI_ID_ASSIGNED:
        info.direction = MM_CALL_DIRECTION_OUTGOING;
        info.state = MM_CALL_STATE_DIALING;
        break;
    case ECPI_PROGRESS:
        if (ibt != 1 || (has_dir && dir != 0) || id >= 32)
            return;
        call = mm_call_list_get_call_by_index (list, (guint8) id);
        if (!call || mm_base_call_get_direction (call) != MM_CALL_DIRECTION_OUTGOING ||
            mm_base_call_get_state (call) != MM_CALL_STATE_DIALING)
            return;
        mm_obj_info (self, "call %u: network plays in-band tones, remote party taken as ringing", id);
        self->priv->inband_calls |= (1u << id);
        info.direction = MM_CALL_DIRECTION_OUTGOING;
        info.state = MM_CALL_STATE_RINGING_OUT;
        break;
    case ECPI_ALERT:
        /* alerting of an incoming call is our own ringing */
        if (has_dir && dir != 0)
            return;
        info.direction = MM_CALL_DIRECTION_OUTGOING;
        info.state = MM_CALL_STATE_RINGING_OUT;
        break;
    case ECPI_CONNECTED:
    case ECPI_ACTIVE:
    case ECPI_HELD:
        call = mm_call_list_get_call_by_index (list, (guint8) id);
        if (call && mm_base_call_get_state (call) == MM_CALL_STATE_TERMINATED)
            return;
        if (call)
            info.direction = mm_base_call_get_direction (call);
        else if (has_dir)
            info.direction = dir ? MM_CALL_DIRECTION_INCOMING : MM_CALL_DIRECTION_OUTGOING;
        else
            return;
        info.state = (type == ECPI_HELD) ? MM_CALL_STATE_HELD : MM_CALL_STATE_ACTIVE;
        break;
    case ECPI_DISCONNECTED:
        call = mm_call_list_get_call_by_index (list, (guint8) id);
        if (call && mm_base_call_get_state (call) != MM_CALL_STATE_TERMINATED)
            mm_base_call_change_state (call, MM_CALL_STATE_TERMINATED,
                                       has_cause ? ecpi_cause_reason (cause) : MM_CALL_STATE_REASON_UNKNOWN);
        return;
    default:
        return;
    }
    mm_iface_modem_voice_report_call (MM_IFACE_MODEM_VOICE (self), &info);
    mm_ims_calls_mtk_eccci_reported (self);
}

static void
cen_received (MMPortSerialAt           *port,
              GMatchInfo               *match_info,
              MMBroadbandModemMtkEccci *self)
{
    g_autoptr(GPtrArray)  fields = NULL;
    g_autofree gchar     *kind = g_match_info_fetch (match_info, 1);
    g_autofree gchar     *rest = g_match_info_fetch (match_info, 2);

    fields = ecpi_split (rest);
    if (*kind == '1')
        mm_ims_calls_mtk_eccci_network_emergency (self, NULL);
    else if (fields->len > 1)
        mm_ims_calls_mtk_eccci_network_emergency (self, g_ptr_array_index (fields, 1));
}

/*****************************************************************************/
/* Incoming call approval (+EAIC)
 *
 * With AT+EAIC=2 (set at power-up) the modem announces
 * an incoming call as
 *   +EAIC: <id>,"<number>",<type>,<call mode>,<seq no>[,...]
 * and goes on with it (+ECPI, RING/+CRING, +CLIP) once the host answers
 * AT+EAIC=0,<id>,<seq no>. This plugin approves every call here:
 * ModemManager learns about the call from the reports
 * that follow. AT+EAIC=1,<id>,<seq no> refuses it: a caller who was refused
 * over IMS already, and is put through once more, or a second call beside one
 * over IMS.
 *
 * A call over IMS with its context in the modem is announced in the same way,
 * before the service has said a word about it, and the service gives the
 * modem some seconds for the answer: it cannot wait for that word. */

/* <call mode> of calls over IMS: voice, video, conferences. Not seen on the device yet, so nothing depends on it but
 * whether a caller refused a moment ago rings again. */
#define CALL_MODE_IMS_FIRST 20
#define CALL_MODE_IMS_LAST  25

static void
eaic_approve_ready (MMBaseModem  *self,
                    GAsyncResult *res,
                    gpointer      user_data)
{
    g_autoptr(GError) error = NULL;

    if (!mm_base_modem_at_command_finish (self, res, &error))
        mm_obj_warn (self, "couldn't answer for the incoming call: %s", error->message);
}

static void
eaic_received (MMPortSerialAt           *port,
               GMatchInfo               *match_info,
               MMBroadbandModemMtkEccci *self)
{
    g_autoptr(GPtrArray)  fields = NULL;
    g_autofree gchar     *rest = NULL;
    g_autofree gchar     *cmd = NULL;
    guint                 id = 0;
    guint                 type = 0;
    guint                 mode = 0;
    guint                 seq = 0;
    gboolean              refuse;

    if (!mm_get_uint_from_match_info (match_info, 1, &id))
        return;
    rest = g_match_info_fetch (match_info, 2);
    fields = ecpi_split (rest);
    /* fields: number, type, call mode, seq no, ... */
    ecpi_field_uint (fields, 1, &type);
    ecpi_field_uint (fields, 2, &mode);
    if (!ecpi_field_uint (fields, 3, &seq)) {
        mm_obj_warn (self, "incoming call %u announced without sequence number: not approved", id);
        return;
    }
    refuse = mm_ims_calls_mtk_eccci_announced (self, id, g_ptr_array_index (fields, 0),
                                               mode >= CALL_MODE_IMS_FIRST && mode <= CALL_MODE_IMS_LAST);
    mm_obj_info (self, "incoming call %u announced (type %u, mode %u, seq %u): %s", id, type, mode, seq,
                 refuse ? "refusing" : "approving");
    cmd = g_strdup_printf ("+EAIC=%u,%u,%u", refuse ? 1 : 0, id, seq);
    mm_base_modem_at_command (MM_BASE_MODEM (self), cmd, 5, FALSE,
                              (GAsyncReadyCallback) eaic_approve_ready, NULL);
}

/*****************************************************************************/
/* Calls: hang up with AT+CHLD=1<id>
 *
 * A single call is ended with AT+CHLD=1<id> only, waiting for the
 * answer. ModemManager gives AT+CHLD=1<id> 2 s and then sends AT+CHUP. A
 * call still being set up after the fallback from LTE to 2G took longer to
 * release: the late answer went to AT+CHUP, one answer was missing, and the
 * next ATD of the same modem start got no answer at all. Here AT+CHLD=1<id>
 * gets HANGUP_TIMEOUT; AT+CHUP is only the fallback when the modem refuses
 * AT+CHLD (or the call has no id yet), not when it is slow. With a second
 * call AT+CHUP is never sent, it says not which one it ends: a call without
 * id gets it from the call list, and a refusal is an error. ModemManager
 * takes the call as ended then; the calls are compared with the modem, which
 * brings it back when it still exists. */

static void call_sync_schedule (MMBroadbandModemMtkEccci *self);

static void
call_count_cb (MMBaseCall *call,
               guint      *n)
{
    MMCallState state = mm_base_call_get_state (call);

    /* unknown: created, but not dialed yet */
    if (state != MM_CALL_STATE_TERMINATED && state != MM_CALL_STATE_UNKNOWN)
        (*n)++;
}

static guint
call_count (MMBroadbandModemMtkEccci *self)
{
    g_autoptr(MMCallList) list = NULL;
    guint                 n = 0;

    g_object_get (self, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
    if (list)
        mm_call_list_foreach (list, (MMCallListForeachFunc) call_count_cb, &n);
    return n;
}

#define MM_TYPE_CALL_MTK_ECCCI (mm_call_mtk_eccci_get_type ())

typedef struct {
    MMBaseCall parent;
} MMCallMtkEccci;

typedef struct {
    MMBaseCallClass parent;
} MMCallMtkEccciClass;

static GType mm_call_mtk_eccci_get_type (void);
G_DEFINE_TYPE (MMCallMtkEccci, mm_call_mtk_eccci, MM_TYPE_BASE_CALL)

static gboolean
call_hangup_finish (MMBaseCall    *self,
                    GAsyncResult  *res,
                    GError       **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
call_chup_ready (MMBaseModem  *modem,
                 GAsyncResult *res,
                 GTask        *task)
{
    GError *error = NULL;

    if (!mm_base_modem_at_command_finish (modem, res, &error))
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
call_chup (GTask *task)
{
    g_autoptr(MMBaseModem) modem = NULL;

    g_object_get (g_task_get_source_object (task), MM_BASE_CALL_MODEM, &modem, NULL);
    mm_base_modem_at_command (modem, "+CHUP", 5, FALSE, (GAsyncReadyCallback) call_chup_ready, task);
}

static void
call_chld_ready (MMBaseModem  *modem,
                 GAsyncResult *res,
                 GTask        *task)
{
    MMBaseCall *self = g_task_get_source_object (task);
    GError     *error = NULL;

    if (mm_base_modem_at_command_finish (modem, res, &error)) {
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    if (g_error_matches (error, MM_SERIAL_ERROR, MM_SERIAL_ERROR_RESPONSE_TIMEOUT)) {
        /* no second command while the first one is still pending in the modem */
        mm_obj_warn (self, "no answer to hanging up call %u within %u s", mm_base_call_get_index (self),
                     HANGUP_TIMEOUT);
        call_sync_schedule (MM_BROADBAND_MODEM_MTK_ECCCI (modem));
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    if (call_count (MM_BROADBAND_MODEM_MTK_ECCCI (modem)) > 1) {
        mm_obj_warn (self, "hanging up call %u refused: %s", mm_base_call_get_index (self), error->message);
        call_sync_schedule (MM_BROADBAND_MODEM_MTK_ECCCI (modem));
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    mm_obj_info (self, "hanging up call %u refused (%s), trying AT+CHUP", mm_base_call_get_index (self),
                 error->message);
    g_error_free (error);
    call_chup (task);
}

static void
call_hangup_chld (GTask *task)
{
    MMBaseCall             *self = g_task_get_source_object (task);
    g_autoptr(MMBaseModem)  modem = NULL;
    g_autofree gchar       *cmd = NULL;

    g_object_get (self, MM_BASE_CALL_MODEM, &modem, NULL);
    cmd = g_strdup_printf ("+CHLD=1%u", mm_base_call_get_index (self));
    mm_base_modem_at_command (modem, cmd, HANGUP_TIMEOUT, FALSE, (GAsyncReadyCallback) call_chld_ready, task);
}

static void
call_index_ready (MMIfaceModemVoice *modem,
                  GAsyncResult      *res,
                  GTask             *task)
{
    MMBaseCall *self = g_task_get_source_object (task);

    mm_iface_modem_voice_reload_all_calls_finish (modem, res, NULL);
    if (mm_base_call_get_state (self) == MM_CALL_STATE_TERMINATED)
        g_task_return_boolean (task, TRUE);
    else if (mm_base_call_get_index (self)) {
        call_hangup_chld (task);
        return;
    } else
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_RETRY,
                                 "the modem has not told the id of this call yet");
    g_object_unref (task);
}

static void
call_hangup (MMBaseCall          *self,
             GAsyncReadyCallback  callback,
             gpointer             user_data)
{
    g_autoptr(MMBaseModem)  modem = NULL;
    GTask                  *task;

    g_object_get (self, MM_BASE_CALL_MODEM, &modem, NULL);
    if (mm_ims_calls_mtk_eccci_hangup (MM_BROADBAND_MODEM_MTK_ECCCI (modem), self, callback, user_data))
        return;
    task = g_task_new (self, NULL, callback, user_data);
    if (mm_base_call_get_index (self)) {
        call_hangup_chld (task);
        return;
    }
    if (call_count (MM_BROADBAND_MODEM_MTK_ECCCI (modem)) > 1)
        mm_iface_modem_voice_reload_all_calls (MM_IFACE_MODEM_VOICE (modem), (GAsyncReadyCallback) call_index_ready, task);
    else
        call_chup (task);
}

/* The other commands go over IMS or as in ModemManager. Every task of a call, from here or from there, has a boolean:
 * call_hangup_finish() is the end of all of them. */

static void
call_start (MMBaseCall          *self,
            GCancellable        *cancellable,
            GAsyncReadyCallback  callback,
            gpointer             user_data)
{
    g_autoptr(MMBaseModem) modem = NULL;

    g_object_get (self, MM_BASE_CALL_MODEM, &modem, NULL);
    if (!mm_ims_calls_mtk_eccci_start (MM_BROADBAND_MODEM_MTK_ECCCI (modem), self, callback, user_data))
        MM_BASE_CALL_CLASS (mm_call_mtk_eccci_parent_class)->start (self, cancellable, callback, user_data);
}

static void
call_accept (MMBaseCall          *self,
             GAsyncReadyCallback  callback,
             gpointer             user_data)
{
    g_autoptr(MMBaseModem) modem = NULL;

    g_object_get (self, MM_BASE_CALL_MODEM, &modem, NULL);
    if (!mm_ims_calls_mtk_eccci_accept (MM_BROADBAND_MODEM_MTK_ECCCI (modem), self, callback, user_data))
        MM_BASE_CALL_CLASS (mm_call_mtk_eccci_parent_class)->accept (self, callback, user_data);
}

static void
call_send_dtmf (MMBaseCall          *self,
                const gchar         *dtmf,
                GAsyncReadyCallback  callback,
                gpointer             user_data)
{
    g_autoptr(MMBaseModem) modem = NULL;

    g_object_get (self, MM_BASE_CALL_MODEM, &modem, NULL);
    if (!mm_ims_calls_mtk_eccci_dtmf (MM_BROADBAND_MODEM_MTK_ECCCI (modem), self, dtmf, callback, user_data))
        MM_BASE_CALL_CLASS (mm_call_mtk_eccci_parent_class)->send_dtmf (self, dtmf, callback, user_data);
}

static void
mm_call_mtk_eccci_init (MMCallMtkEccci *self)
{
}

static void
mm_call_mtk_eccci_class_init (MMCallMtkEccciClass *klass)
{
    MMBaseCallClass *base_call_class = MM_BASE_CALL_CLASS (klass);

    base_call_class->start = call_start;
    base_call_class->start_finish = call_hangup_finish;
    base_call_class->accept = call_accept;
    base_call_class->accept_finish = call_hangup_finish;
    base_call_class->hangup = call_hangup;
    base_call_class->hangup_finish = call_hangup_finish;
    base_call_class->send_dtmf = call_send_dtmf;
    base_call_class->send_dtmf_finish = call_hangup_finish;
}

static MMBaseCall *
voice_create_call (MMIfaceModemVoice *self,
                   MMCallDirection    direction,
                   const gchar       *number)
{
    /* +CLCC works on this modem: the same flags as the generic modem with +CLCC */
    return MM_BASE_CALL (g_object_new (MM_TYPE_CALL_MTK_ECCCI,
                                       MM_BASE_CALL_MODEM, self,
                                       "direction", direction,
                                       "number", number,
                                       MM_BASE_CALL_SKIP_INCOMING_TIMEOUT, TRUE,
                                       MM_BASE_CALL_SUPPORTS_DIALING_TO_RINGING, TRUE,
                                       MM_BASE_CALL_SUPPORTS_RINGING_TO_ACTIVE, TRUE,
                                       NULL));
}

/*****************************************************************************/
/* Network channels (dual SIM)
 *
 * In the multiplexer the modem sends the interface reports (+EIF) of a new
 * PDN only on one channel shared by both SIMs (DLCI 44, measured; the reply
 * to AT+EAPNACT has none, and AT+EPDN=<id>,"ifst" then runs into a timeout).
 * The reports are read there and the interface commands
 * (AT+EIF=<id>,"ifst","up"|"down",...) go on a second shared channel (DLCI 45).
 * Both channels belong to the modem object of the data SIM, like the net
 * ports (udev: ID_MM_MTK_ECCCI_NETAGENT=urc|cmd, physdev uid of the data
 * SIM, see 77-mm-mtk-eccci.rules). ModemManager opens only the primary and
 * secondary port by itself, so these two are opened here with the ports and
 * stay open while the modem object lives; the port table owns them. An IMS
 * bearer of the other SIM uses them there (see "The modem objects of both
 * SIMs"). */

static MMPortSerialAt *
find_nw_port (MMBroadbandModemMtkEccci *self,
              const gchar              *kind)
{
    MMPortSerialAt *found = NULL;
    GList          *ports;
    GList          *l;

    ports = mm_base_modem_find_ports (MM_BASE_MODEM (self), MM_PORT_SUBSYS_TTY, MM_PORT_TYPE_AT);
    for (l = ports; l && !found; l = g_list_next (l)) {
        MMKernelDevice *kernel_device = mm_port_peek_kernel_device (MM_PORT (l->data));
        const gchar    *v;

        v = kernel_device ? mm_kernel_device_get_property (kernel_device, "ID_MM_MTK_ECCCI_NETAGENT") : NULL;
        if (v && g_str_equal (v, kind))
            found = MM_PORT_SERIAL_AT (l->data);
    }
    g_list_free_full (ports, g_object_unref);
    return found;
}

static MMPortSerialAt *
open_nw_port (MMBroadbandModemMtkEccci *self,
              const gchar              *kind)
{
    MMPortSerialAt    *port;
    g_autoptr(GError)  error = NULL;

    port = find_nw_port (self, kind);
    if (!port)
        return NULL;
    if (!mm_port_serial_is_open (MM_PORT_SERIAL (port)) &&
        !mm_port_serial_open (MM_PORT_SERIAL (port), &error)) {
        mm_obj_warn (self, "network channel (%s) %s not opened: %s", kind,
                     mm_port_get_device (MM_PORT (port)), error->message);
        return NULL;
    }
    mm_obj_msg (self, "network channel (%s): %s", kind, mm_port_get_device (MM_PORT (port)));
    return port;
}

MMPortSerialAt *
mm_broadband_modem_mtk_eccci_peek_nw_cmd_port (MMBroadbandModemMtkEccci *self)
{
    GList *l;

    if (self->priv->nw_cmd)
        return self->priv->nw_cmd;
    for (l = modem_objects; self->priv->sim && l; l = g_list_next (l))
        if (MM_BROADBAND_MODEM_MTK_ECCCI (l->data)->priv->nw_cmd)
            return MM_BROADBAND_MODEM_MTK_ECCCI (l->data)->priv->nw_cmd;
    return NULL;
}

gboolean
mm_broadband_modem_mtk_eccci_has_nw_urc_port (MMBroadbandModemMtkEccci *self)
{
    GList *l;

    if (self->priv->nw_urc)
        return TRUE;
    for (l = modem_objects; self->priv->sim && l; l = g_list_next (l))
        if (MM_BROADBAND_MODEM_MTK_ECCCI (l->data)->priv->nw_urc)
            return TRUE;
    return FALSE;
}

static void
setup_nw_ports (MMBroadbandModemMtkEccci *self)
{
    if (!self->priv->sim || self->priv->nw_urc)
        return;
    /* weak: the other modem object must not use them once they are gone */
    g_set_weak_pointer (&self->priv->nw_urc, open_nw_port (self, "urc"));
    if (self->priv->nw_urc)
        mm_port_serial_at_add_unsolicited_msg_handler (self->priv->nw_urc, self->priv->eif_regex,
                                                       (MMPortSerialAtUnsolicitedMsgFn) eif_received,
                                                       self, NULL);
    g_set_weak_pointer (&self->priv->nw_cmd, open_nw_port (self, "cmd"));
    if (self->priv->nw_cmd)
        /* echo off, verbose result codes, as on the other channels */
        mm_port_serial_at_run_init_sequence (self->priv->nw_cmd);
}

/* AT channel of the SIM card, for voice over LTE only (mm-ims-card-mtk-eccci.c). Like the network channels it is neither
 * primary nor secondary port, so nothing else uses it. */
static MMPortSerialAt *
find_card_port (MMBroadbandModemMtkEccci *self)
{
    MMPortSerialAt *found = NULL;
    GList          *ports;
    GList          *l;

    ports = mm_base_modem_find_ports (MM_BASE_MODEM (self), MM_PORT_SUBSYS_TTY, MM_PORT_TYPE_AT);
    for (l = ports; l && !found; l = g_list_next (l)) {
        MMKernelDevice *kernel_device = mm_port_peek_kernel_device (MM_PORT (l->data));

        if (kernel_device && mm_kernel_device_get_property_as_boolean (kernel_device, "ID_MM_MTK_ECCCI_CARD"))
            found = MM_PORT_SERIAL_AT (l->data);
    }
    g_list_free_full (ports, g_object_unref);
    return found;
}

static void
setup_ports (MMBroadbandModem *_self)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (_self);

    MM_BROADBAND_MODEM_CLASS (mm_broadband_modem_mtk_eccci_parent_class)->setup_ports (_self);

    /* dual SIM, data SIM: +EIF on the network channel */
    setup_nw_ports (self);
    /* single SIM: one port; dual SIM: the URCs come on the secondary port */
    add_urc_handler (self, self->priv->eif_regex, (MMPortSerialAtUnsolicitedMsgFn) eif_received);
    add_urc_handler (self, self->priv->ignored_urc_regex, NULL);
    add_urc_handler (self, self->priv->sim_urc_regex, NULL);
    add_urc_handler (self, self->priv->sbp_regex, (MMPortSerialAtUnsolicitedMsgFn) sbp_received);
    add_urc_handler (self, self->priv->cen_regex, (MMPortSerialAtUnsolicitedMsgFn) cen_received);
    add_urc_handler (self, self->priv->ecpi_regex, (MMPortSerialAtUnsolicitedMsgFn) ecpi_received);
    add_urc_handler (self, self->priv->eaic_regex, (MMPortSerialAtUnsolicitedMsgFn) eaic_received);
    if (self->priv->sim)
        mm_ims_mtk_eccci_setup (self, self->priv->sim, find_card_port (self));
}

/*****************************************************************************/
/* Operator settings of the modem (+ESBPID, +EDSBP): logged only */

static void
sbp_received (MMPortSerialAt           *port,
              GMatchInfo               *match_info,
              MMBroadbandModemMtkEccci *self)
{
    g_autofree gchar *what = NULL;
    g_autofree gchar *rest = NULL;

    what = g_match_info_fetch (match_info, 1);
    rest = g_match_info_fetch (match_info, 2);
    mm_obj_info (self, "operator settings of the modem: +%s: %s", what, rest);
}

/*****************************************************************************/
/* SIM hot swap (Modem interface)
 *
 * The SIM tray can be pulled and pushed in while the modem runs. Without
 * notice ModemManager kept the old SIM and the modem the settings made for it
 * at power-up: with another SIM the modem stayed on 2G (no LTE attach was
 * tried) until it was restarted. The modem reports the SIM slot when
 * AT+ESIMS=1 is set at start; once a new SIM is ready it needs the same
 * settings as at power-up (data settings, APN table, initial attach APN)
 * and the radio switched on again. Here the reports make ModemManager probe
 * the modem anew, which does just that: the modem object is disabled
 * (AT+CFUN=4), created again for the SIM now in the slot, and enabled
 * (packet service set-up, AT+CFUN=1) when NetworkManager wants the radio on.
 *
 * Reports:
 *   +ESIMS: 0,11   SIM pulled out
 *   +ESIMS: 1,12   SIM pushed in (the SIM is still starting up)
 *   +ESIMS: 1,29   SIM ready (also comes at start)
 * A SIM pulled out or pushed in starts the new probe. "SIM ready" does so
 * only when ModemManager has no usable SIM (e.g. the push-in report came
 * while the modem object was being created anew). Other causes are only
 * logged. The serial ports stay open while the modem has no SIM, so a SIM
 * pushed in later is seen as well; the modem object of an empty slot (failed,
 * nothing to disable) is probed anew at once. A SIM pulled out or pushed in
 * is also passed on to the system service (SIM_CHECK_FILE), from the modem
 * object of an empty slot as well: the number of SIMs may have changed, and
 * with it the roles of the SIMs. */

static gboolean
modem_setup_sim_hot_swap_finish (MMIfaceModem  *self,
                                 GAsyncResult  *res,
                                 GError       **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void modem_cleanup_sim_hot_swap (MMIfaceModem *_self);

static void
esims_received (MMPortSerialAt           *port,
                GMatchInfo               *match_info,
                MMBroadbandModemMtkEccci *self)
{
    MMModemState state = MM_MODEM_STATE_UNKNOWN;
    guint        present = 0;
    guint        cause = 0;
    gboolean     event;

    if (!mm_get_uint_from_match_info (match_info, 1, &present) ||
        !mm_get_uint_from_match_info (match_info, 2, &cause))
        return;
    g_object_get (self, MM_IFACE_MODEM_STATE, &state, NULL);

    if (!present)
        event = (cause == 11);
    else
        event = (cause == 12 || (cause == 29 && state == MM_MODEM_STATE_FAILED));
    mm_obj_info (self, "SIM slot report: %s, cause %u%s", present ? "SIM present" : "no SIM", cause,
                 event ? (self->priv->sim_event_sent ? " (SIM event already handled)" : ": SIM changed") : "");
    /* the system service checks the slots (also for a SIM pushed into an empty slot, cause 29) */
    if (cause == 11 || cause == 12 || event) {
        g_autoptr(GError) error = NULL;

        if (!g_file_set_contents (SIM_CHECK_FILE, "", 0, &error))
            mm_obj_warn (self, "SIM slot check not requested: %s", error->message);
    }
    if (!event || self->priv->sim_event_sent)
        return;
    self->priv->sim_event_sent = TRUE;
    mm_ims_mtk_eccci_card_gone (self);
    /* a failed modem (no SIM) has nothing to disable: probed anew right away */
    if (state == MM_MODEM_STATE_FAILED) {
        modem_cleanup_sim_hot_swap (MM_IFACE_MODEM (self));
        mm_base_modem_set_reprobe (MM_BASE_MODEM (self), TRUE);
        mm_base_modem_set_valid (MM_BASE_MODEM (self), FALSE);
        return;
    }
    mm_iface_modem_process_sim_event (MM_IFACE_MODEM (self));
}

static void
esims_enable_ready (MMBaseModem  *_self,
                    GAsyncResult *res,
                    GTask        *task)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (_self);
    GError                   *error = NULL;

    if (!mm_base_modem_at_command_finish (_self, res, &error)) {
        g_prefix_error (&error, "SIM slot reports (AT+ESIMS=1) refused: ");
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    add_urc_handler (self, self->priv->esims_regex, (MMPortSerialAtUnsolicitedMsgFn) esims_received);
    /* keep the ports open while there is no SIM, to see it pushed in */
    if (!mm_broadband_modem_sim_hot_swap_ports_context_init (MM_BROADBAND_MODEM (self), &error)) {
        mm_obj_warn (self, "SIM hot swap: ports not kept open: %s", error->message);
        g_clear_error (&error);
    }
    /* That context holds the primary port only. The reports come on the URC
     * channel (secondary port), and the modem sends the URCs of a SIM only
     * while all its channels are open: without a SIM (modem not enabled) a
     * SIM pushed in was never reported. */
    if (!self->priv->esims_port) {
        MMPortSerialAt *port = mm_base_modem_get_port_secondary (MM_BASE_MODEM (self));

        if (port && !mm_port_serial_open (MM_PORT_SERIAL (port), &error)) {
            mm_obj_warn (self, "SIM hot swap: URC channel not kept open: %s", error->message);
            g_clear_error (&error);
            g_clear_object (&port);
        }
        self->priv->esims_port = port;
    }
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
modem_setup_sim_hot_swap (MMIfaceModem        *self,
                          GAsyncReadyCallback  callback,
                          gpointer             user_data)
{
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+ESIMS=1", 5, FALSE,
                              (GAsyncReadyCallback) esims_enable_ready,
                              g_task_new (self, NULL, callback, user_data));
}

static void
modem_cleanup_sim_hot_swap (MMIfaceModem *_self)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (_self);

    add_urc_handler (self, self->priv->esims_regex, NULL);
    mm_broadband_modem_sim_hot_swap_ports_context_reset (MM_BROADBAND_MODEM (self));
    if (self->priv->esims_port) {
        mm_port_serial_close (MM_PORT_SERIAL (self->priv->esims_port));
        g_clear_object (&self->priv->esims_port);
    }
}

/*****************************************************************************/
/* Attach APN and APN table
 *
 * The packet service set-up before the radio goes on, in this order:
 *   AT+ECNCFG=1,0,,0          mobile data on, data roaming off
 *   AT+EDALLOW=2,1            data SIM = SIM 1
 *   AT+EAPNLOCK=1, AT+EAPNSET (clear), per APN
 *     AT+EAPNSET="<apn>",1,"<user>","<pwd>" and
 *     AT+EAPNSET="<apn>",2,"type=default;protocol=<P>;roaming_protocol=<P>;authtype=<a>;..."
 *   AT+EAPNLOCK=0             (the PDN command index of each APN is 0)
 *   AT+EIAAPN="<apn>",0,"<P>","<P>",0,"","" when the modem lists the feature
 *     "Full IA Parameter Supported" in AT+EMDVER?, else AT+EIAAPN="<apn>",0
 *     (the other form when the first one fails)
 *   AT+EIAREG=1               attach reported as +EIAREG
 * The query form AT+EDALLOW? must never be sent: afterwards the AT channel
 * answered only errors until the modem restarted.
 *
 * The table always keeps the attach APN entry as set up at power-up. A
 * bearer for another APN (a user setting, or the APN NetworkManager picks
 * from its provider database) adds a second entry instead of replacing it:
 * changing the attach APN entry while attached cost the LTE packet service
 * on the device, and with a wrong APN the modem fell back to 2G without
 * packet service until it was restarted.
 *
 * The attach APN is set per SIM with the initial EPS bearer settings
 * (NetworkManager sets them from the connection before it connects): they
 * are kept in APN_STORE_FILE under the ICCID of the SIM. ModemManager
 * switches the radio off (AT+CFUN=4) before it sets them and back on
 * afterwards, so the new attach APN goes to the modem with the packet service
 * set-up of the next power-up, as at every start; settings equal to the
 * stored ones are skipped. Without settings for the SIM the attach APN is
 * empty: the network attaches with the default APN of the subscription, and
 * the APN table has no attach entry. Some networks refuse a data
 * connection with another APN than the attach APN (+CME ERROR: 4102 on
 * AT+EAPNACT); a connection with the attach APN reuses the PDN of the attach,
 * whatever credentials it gives. The entry of an IMS bearer is a third one
 * with the type ims, next to the one of the internet bearer: neither removes
 * the other.
 *
 * MM compares user and auth but ignores the password for initial EPS
 * settings. Keep the password in NetworkManager only. Neither user nor
 * password is given to the modem for the attach: with PAP/CHAP credentials of
 * a provider database in the attach APN entry the network did not take the LTE attach and the modem fell back to 2G
 * after some 45 s, with the same APN without credentials it attached at once. */

typedef struct {
    gchar *apn;
    gchar *protocol;
    gchar *user;
    guint  auth;
} AttachSettings;

static void
attach_settings_clear (AttachSettings *s)
{
    g_clear_pointer (&s->apn, g_free);
    g_clear_pointer (&s->protocol, g_free);
    g_clear_pointer (&s->user, g_free);
    s->auth = 0;
}

static gboolean
apn_name_usable (const gchar *apn)
{
    if (!apn || !apn[0])
        return FALSE;
    for (; *apn; apn++)
        if (!g_ascii_isalnum (*apn) && *apn != '.' && *apn != '-' && *apn != '_')
            return FALSE;
    return TRUE;
}

/* IP, IPV6 or IPV4V6 (static strings), NULL for anything else */
static const gchar *
protocol_name (const gchar *p)
{
    if (!p)
        return NULL;
    if (g_ascii_strcasecmp (p, "IP") == 0)
        return "IP";
    if (g_ascii_strcasecmp (p, "IPV6") == 0)
        return "IPV6";
    if (g_ascii_strcasecmp (p, "IPV4V6") == 0)
        return "IPV4V6";
    return NULL;
}

static gchar *
sim_iccid (MMBroadbandModemMtkEccci *self)
{
    g_autoptr(MMBaseSim)  sim = NULL;
    const gchar          *iccid = NULL;

    g_object_get (self, MM_IFACE_MODEM_SIM, &sim, NULL);
    if (sim)
        iccid = mm_gdbus_sim_get_sim_identifier (MM_GDBUS_SIM (sim));
    return (iccid && iccid[0]) ? g_strdup (iccid) : NULL;
}

/* attach APN of the SIM of this modem object: stored for its ICCID, else none */
static void
read_attach_settings (MMBroadbandModemMtkEccci *self,
                      AttachSettings           *s)
{
    g_autoptr(GKeyFile)  store = g_key_file_new ();
    g_autofree gchar    *iccid = sim_iccid (self);
    g_autofree gchar    *apn = NULL;
    g_autofree gchar    *protocol = NULL;
    memset (s, 0, sizeof (*s));
    if (iccid && g_key_file_load_from_file (store, APN_STORE_FILE, G_KEY_FILE_NONE, NULL) &&
        (apn = g_key_file_get_string (store, iccid, "apn", NULL)) && apn_name_usable (apn)) {
        protocol = g_key_file_get_string (store, iccid, "protocol", NULL);
        s->apn = g_steal_pointer (&apn);
        s->protocol = g_strdup (protocol_name (protocol) ? protocol_name (protocol) : APN_DEFAULT_PROT);
        s->user = g_key_file_get_string (store, iccid, "user", NULL);
        s->auth = g_key_file_get_integer (store, iccid, "auth", NULL);
        return;
    }
    s->apn = g_strdup ("");
    s->protocol = g_strdup (APN_DEFAULT_PROT);
}

/* the attach APN of this modem object as it will be set at the next power-up */
static void
load_attach_settings (MMBroadbandModemMtkEccci *self)
{
    AttachSettings s;

    read_attach_settings (self, &s);
    g_free (self->priv->ia_apn);
    g_free (self->priv->ia_protocol);
    /* the credentials are not given to the modem for the attach */
    self->priv->ia_apn = g_steal_pointer (&s.apn);
    self->priv->ia_protocol = g_steal_pointer (&s.protocol);
    attach_settings_clear (&s);
}

gboolean
mm_broadband_modem_mtk_eccci_get_attach_apn (MMBroadbandModemMtkEccci  *self,
                                             const gchar              **apn,
                                             const gchar              **protocol)
{
    /* not powered up by this plugin yet: the configured APN */
    if (!self->priv->ia_apn)
        load_attach_settings (self);
    *apn = self->priv->ia_apn;
    *protocol = self->priv->ia_protocol;
    return self->priv->table_loaded;
}

MMMtkEccciApnEntry *
mm_broadband_modem_mtk_eccci_apn_entry_new (gboolean     ims,
                                            const gchar *apn,
                                            const gchar *protocol,
                                            const gchar *user,
                                            const gchar *password,
                                            guint        authtype)
{
    MMMtkEccciApnEntry *entry = g_new0 (MMMtkEccciApnEntry, 1);

    entry->apn = g_strdup (apn);
    entry->credentials = g_strdup_printf ("+EAPNSET=\"%s\",1,\"%s\",\"%s\"",
                                          apn, user ? user : "", password ? password : "");
    entry->settings = g_strdup_printf ("+EAPNSET=\"%s\",2,\"type=%s;protocol=%s;roaming_protocol=%s;"
                                       "authtype=%u;carrier_enabled=1;max_conns=0;max_conns_time=0;"
                                       "wait_time=0;bearer_bitmask=%s;inactive_timer=0\"",
                                       apn, ims ? "ims" : "default", protocol, protocol, authtype,
                                       ims ? PS_ANY_BEARER : PS_NOT_WLAN);
    return entry;
}

void
mm_broadband_modem_mtk_eccci_apn_entry_free (MMMtkEccciApnEntry *entry)
{
    g_free (entry->apn);
    g_free (entry->credentials);
    g_free (entry->settings);
    g_free (entry);
}

static MMMtkEccciApnEntry *
apn_entry_copy (const MMMtkEccciApnEntry *entry)
{
    MMMtkEccciApnEntry *copy;

    if (!entry)
        return NULL;
    copy = g_new0 (MMMtkEccciApnEntry, 1);
    copy->apn = g_strdup (entry->apn);
    copy->credentials = g_strdup (entry->credentials);
    copy->settings = g_strdup (entry->settings);
    return copy;
}

static gboolean
apn_entry_equal (const MMMtkEccciApnEntry *a,
                 const MMMtkEccciApnEntry *b)
{
    return a && b && g_str_equal (a->credentials, b->credentials) && g_str_equal (a->settings, b->settings);
}

const gchar *
mm_broadband_modem_mtk_eccci_get_table_apn (MMBroadbandModemMtkEccci *self,
                                            gboolean                  ims)
{
    MMMtkEccciApnEntry *entry = ims ? self->priv->table_ims : self->priv->table_extra;

    return entry ? entry->apn : NULL;
}

void
mm_broadband_modem_mtk_eccci_forget_table_apn (MMBroadbandModemMtkEccci *self,
                                               gboolean                  ims)
{
    MMMtkEccciApnEntry **slot = ims ? &self->priv->table_ims : &self->priv->table_extra;

    if (!*slot)
        return;
    g_clear_pointer (slot, mm_broadband_modem_mtk_eccci_apn_entry_free);
    self->priv->table_dirty = TRUE;
}

static void
add_apn_entry (GPtrArray                *cmds,
               const MMMtkEccciApnEntry *entry)
{
    if (!entry)
        return;
    g_ptr_array_add (cmds, g_strdup (entry->credentials));
    g_ptr_array_add (cmds, g_strdup (entry->settings));
}

static GPtrArray *
apn_table_commands (MMBroadbandModemMtkEccci *self,
                    const MMMtkEccciApnEntry *extra,
                    const MMMtkEccciApnEntry *ims)
{
    GPtrArray   *cmds;
    const gchar *ia_apn, *ia_protocol;

    mm_broadband_modem_mtk_eccci_get_attach_apn (self, &ia_apn, &ia_protocol);
    cmds = g_ptr_array_new_with_free_func (g_free);
    g_ptr_array_add (cmds, g_strdup ("+EAPNLOCK=1"));
    g_ptr_array_add (cmds, g_strdup ("+EAPNSET"));
    /* the attach APN entry without credentials, see above */
    if (ia_apn[0]) {
        MMMtkEccciApnEntry *attach;

        attach = mm_broadband_modem_mtk_eccci_apn_entry_new (FALSE, ia_apn, ia_protocol, NULL, NULL, 0);
        add_apn_entry (cmds, attach);
        mm_broadband_modem_mtk_eccci_apn_entry_free (attach);
    }
    add_apn_entry (cmds, extra);
    add_apn_entry (cmds, ims);
    g_ptr_array_add (cmds, g_strdup ("+EAPNLOCK=0"));
    return cmds;
}

/* An internet bearer brings its own entry (NULL: the attach APN), an IMS
 * bearer always one. The other entry stays in the table. */
GPtrArray *
mm_broadband_modem_mtk_eccci_begin_table_write (MMBroadbandModemMtkEccci *self,
                                                gpointer                  writer,
                                                gboolean                  ims,
                                                const MMMtkEccciApnEntry *entry)
{
    const gchar *ia_apn, *ia_protocol;
    gboolean     current;

    current = mm_broadband_modem_mtk_eccci_get_attach_apn (self, &ia_apn, &ia_protocol) && !self->priv->table_dirty;
    if (current && (!entry || apn_entry_equal (entry, ims ? self->priv->table_ims : self->priv->table_extra)))
        return NULL;
    self->priv->table_writer = writer;
    return ims ? apn_table_commands (self, self->priv->table_extra, entry) :
                 apn_table_commands (self, entry, self->priv->table_ims);
}

gboolean
mm_broadband_modem_mtk_eccci_is_table_busy (MMBroadbandModemMtkEccci *self)
{
    return self->priv->table_writer != NULL;
}

void
mm_broadband_modem_mtk_eccci_end_table_write (MMBroadbandModemMtkEccci *self,
                                              gpointer                  writer,
                                              gboolean                  ims,
                                              const MMMtkEccciApnEntry *entry,
                                              gboolean                  written)
{
    MMMtkEccciApnEntry **slot = ims ? &self->priv->table_ims : &self->priv->table_extra;

    if (self->priv->table_writer != writer)
        return;
    self->priv->table_writer = NULL;
    if (!written) {
        /* the entries of the other bearers may be missing now, too */
        if (ims_used)
            self->priv->table_dirty = TRUE;
        return;
    }
    /* every table write includes the attach APN entry */
    self->priv->table_loaded = TRUE;
    self->priv->table_dirty = FALSE;
    g_clear_pointer (slot, mm_broadband_modem_mtk_eccci_apn_entry_free);
    *slot = apn_entry_copy (entry);
}

/* bearer properties of attach settings */
static MMBearerProperties *
attach_properties (const gchar *apn,
                   const gchar *protocol,
                   const gchar *user,
                   guint        auth)
{
    MMBearerProperties *props = mm_bearer_properties_new ();
    MMBearerIpFamily    family = MM_BEARER_IP_FAMILY_IPV4;

    if (g_strcmp0 (protocol, "IPV6") == 0)
        family = MM_BEARER_IP_FAMILY_IPV6;
    else if (g_strcmp0 (protocol, "IPV4V6") == 0)
        family = MM_BEARER_IP_FAMILY_IPV4V6;
    /* no APN (the default APN of the network) is no APN in the settings, as requested */
    if (apn && apn[0])
        mm_bearer_properties_set_apn (props, apn);
    mm_bearer_properties_set_ip_type (props, family);
    if (user && user[0]) {
        mm_bearer_properties_set_user (props, user);
        mm_bearer_properties_set_allowed_auth (props, auth == 1 ? MM_BEARER_ALLOWED_AUTH_PAP :
                                                      auth == 2 ? MM_BEARER_ALLOWED_AUTH_CHAP :
                                                      auth == 3 ? (MM_BEARER_ALLOWED_AUTH_PAP | MM_BEARER_ALLOWED_AUTH_CHAP) :
                                                                  MM_BEARER_ALLOWED_AUTH_NONE);
    }
    return props;
}

/* Initial EPS bearer settings (3GPP interface): the attach APN of the SIM for the next power-up */
static MMBearerProperties *
modem_3gpp_load_initial_eps_bearer_settings_finish (MMIfaceModem3gpp  *self,
                                                    GAsyncResult      *res,
                                                    GError           **error)
{
    return g_task_propagate_pointer (G_TASK (res), error);
}

static void
modem_3gpp_load_initial_eps_bearer_settings (MMIfaceModem3gpp    *self,
                                             GAsyncReadyCallback  callback,
                                             gpointer             user_data)
{
    GTask          *task = g_task_new (self, NULL, callback, user_data);
    AttachSettings  s;

    read_attach_settings (MM_BROADBAND_MODEM_MTK_ECCCI (self), &s);
    g_task_return_pointer (task, attach_properties (s.apn, s.protocol, s.user, s.auth), g_object_unref);
    attach_settings_clear (&s);
    g_object_unref (task);
}

static gboolean
modem_3gpp_set_initial_eps_bearer_settings_finish (MMIfaceModem3gpp  *self,
                                                   GAsyncResult      *res,
                                                   GError           **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
modem_3gpp_set_initial_eps_bearer_settings (MMIfaceModem3gpp    *_self,
                                            MMBearerProperties  *config,
                                            GAsyncReadyCallback  callback,
                                            gpointer             user_data)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (_self);
    GTask                    *task = g_task_new (self, NULL, callback, user_data);
    g_autoptr(GKeyFile)       store = g_key_file_new ();
    g_autoptr(GError)         error = NULL;
    g_autofree gchar         *iccid = sim_iccid (self);
    g_autofree gchar         *data = NULL;
    const gchar              *apn = mm_bearer_properties_get_apn (config);
    const gchar              *user = mm_bearer_properties_get_user (config);
    const gchar              *protocol;
    MMBearerAllowedAuth       auth = mm_bearer_properties_get_allowed_auth (config);
    guint                     authtype;
    gsize                     len;
    gboolean                  stored;

    if (!iccid) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "no SIM: the attach APN is kept per SIM");
        g_object_unref (task);
        return;
    }
    if (apn && apn[0] && !apn_name_usable (apn)) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS,
                                 "APN contains characters the modem cannot take");
        g_object_unref (task);
        return;
    }
    switch (mm_bearer_properties_get_ip_type (config)) {
    case MM_BEARER_IP_FAMILY_IPV4:
        protocol = "IP";
        break;
    case MM_BEARER_IP_FAMILY_IPV6:
        protocol = "IPV6";
        break;
    case MM_BEARER_IP_FAMILY_IPV4V6:
    case MM_BEARER_IP_FAMILY_NONE:
    case MM_BEARER_IP_FAMILY_ANY:
    default:
        protocol = "IPV4V6";
        break;
    }
    /* authtype: 0 none, 1 PAP, 2 CHAP, 3 PAP or CHAP */
    if (!user || !user[0] || auth == MM_BEARER_ALLOWED_AUTH_NONE)
        authtype = 0;
    else if (auth == MM_BEARER_ALLOWED_AUTH_PAP)
        authtype = 1;
    else if (auth == MM_BEARER_ALLOWED_AUTH_CHAP)
        authtype = 2;
    else
        authtype = 3;

    if (!g_key_file_load_from_file (store, APN_STORE_FILE, G_KEY_FILE_NONE, &error)) {
        if (!g_error_matches (error, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
            g_task_return_error (task, g_steal_pointer (&error));
            g_object_unref (task);
            return;
        }
        g_clear_error (&error);
    }
    /* Replace only this SIM, leaving other SIMs untouched. */
    g_key_file_remove_group (store, iccid, NULL);
    if (apn && apn[0]) {
        g_key_file_set_string (store, iccid, "apn", apn);
        g_key_file_set_string (store, iccid, "protocol", protocol);
        g_key_file_set_string (store, iccid, "user", user ? user : "");
        g_key_file_set_integer (store, iccid, "auth", (gint) authtype);
    }
    data = g_key_file_to_data (store, &len, NULL);
    /* The group names identify SIMs. Keep the file private. */
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    stored = g_file_set_contents_full (APN_STORE_FILE, data, (gssize) len, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error);
    G_GNUC_END_IGNORE_DEPRECATIONS
    if (!stored) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                 "attach APN not stored: %s", error->message);
        g_object_unref (task);
        return;
    }
    mm_obj_msg (self, "attach APN of the SIM: '%s' (%s), set at the next power-up",
                (apn && apn[0]) ? mm_log_str_personal_info (apn) : "network default", protocol);
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

/* Initial EPS bearer (3GPP interface): the attach APN set at the last power-up */
static MMBearerProperties *
modem_3gpp_load_initial_eps_bearer_finish (MMIfaceModem3gpp  *self,
                                           GAsyncResult      *res,
                                           GError           **error)
{
    return g_task_propagate_pointer (G_TASK (res), error);
}

static void
modem_3gpp_load_initial_eps_bearer (MMIfaceModem3gpp    *_self,
                                    GAsyncReadyCallback  callback,
                                    gpointer             user_data)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (_self);
    GTask                    *task = g_task_new (self, NULL, callback, user_data);

    if (!self->priv->table_loaded) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "packet service not set up yet");
        g_object_unref (task);
        return;
    }
    g_task_return_pointer (task,
                           attach_properties (self->priv->ia_apn, self->priv->ia_protocol, NULL, 0),
                           g_object_unref);
    g_object_unref (task);
}

/*****************************************************************************/
/* Radio commands
 *
 * Dual SIM: while AT+CFUN=<n> runs on the channel of one SIM, the modem
 * refuses AT+CFUN and AT+ERAT on the channel of the other SIM at once with
 * +CME ERROR: 0 ("Phone failure"); other commands go through. AT+CFUN=4 takes
 * more than 3 s when the SIM was registered with a data connection. So the
 * radios are switched one at a time and a radio access setting refused this
 * way is repeated. Here all radio commands of all
 * modem objects (AT+CFUN=<n>, AT+ERAT=) go through one queue and run one at a
 * time; a command refused with Phone failure all the same (radio switched on
 * another channel) is queued again after RADIO_RETRY_INTERVAL ms, for up to
 * RADIO_RETRY_LIMIT s, then it fails. The generic power-up of ModemManager
 * sends AT+CFUN=1 without looking at the reply, so the radio is switched on
 * here as well. */

#define RADIO_RETRY_INTERVAL 250 /* ms */
#define RADIO_RETRY_LIMIT    30  /* s */

typedef struct {
    GTask  *task;     /* source object: the modem */
    gchar  *cmd;
    guint   timeout;
    gint64  first;    /* monotonic time of the first attempt */
    guint   attempts;
    gboolean check_calls;
} RadioCommand;

static GQueue   radio_queue = G_QUEUE_INIT;
static gboolean radio_busy;

static void radio_queue_run (void);
static gboolean call_running (MMBroadbandModemMtkEccci *self);

static gboolean
is_radio_command (const gchar *cmd)
{
    return g_str_has_prefix (cmd, "+CFUN=") || g_str_has_prefix (cmd, "+ERAT=");
}

static void
radio_command_free (RadioCommand *rc)
{
    g_object_unref (rc->task);
    g_free (rc->cmd);
    g_free (rc);
}

static gboolean
radio_command_finish (MMBaseModem   *self,
                      GAsyncResult  *res,
                      GError       **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static gboolean
radio_retry_cb (RadioCommand *rc)
{
    g_queue_push_tail (&radio_queue, rc);
    radio_queue_run ();
    return G_SOURCE_REMOVE;
}

static void
radio_command_ready (MMBaseModem  *self,
                     GAsyncResult *res,
                     RadioCommand *rc)
{
    GError *error = NULL;

    radio_busy = FALSE;
    if (mm_base_modem_at_command_finish (self, res, &error)) {
        if (rc->attempts > 1)
            mm_obj_msg (self, "radio: AT%s accepted after %u attempts", rc->cmd, rc->attempts);
        g_task_return_boolean (rc->task, TRUE);
    } else if (g_error_matches (error, MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_PHONE_FAILURE) &&
               g_get_monotonic_time () - rc->first < RADIO_RETRY_LIMIT * G_USEC_PER_SEC) {
        if (rc->attempts == 1)
            mm_obj_info (self, "radio: AT%s refused (%s), again every %u ms",
                         rc->cmd, error->message, RADIO_RETRY_INTERVAL);
        g_error_free (error);
        g_timeout_add (RADIO_RETRY_INTERVAL, (GSourceFunc) radio_retry_cb, rc);
        radio_queue_run ();
        return;
    } else {
        mm_obj_warn (self, "radio: AT%s failed after %u attempts: %s", rc->cmd, rc->attempts, error->message);
        g_task_return_error (rc->task, error);
    }
    radio_command_free (rc);
    radio_queue_run ();
}

/* Only a successful CLCC with no entries permits automatic power-down.
 * Check at dispatch, including retries, rather than when queueing the command. */
static void
radio_check_calls_ready (MMBaseModem  *self,
                         GAsyncResult *res,
                         RadioCommand *rc)
{
    g_autoptr(GError) error = NULL;
    const gchar      *response;

    response = mm_base_modem_at_command_finish (self, res, &error);
    if (!error && response && !response[strspn (response, " \t\r\n")] &&
        !call_running (MM_BROADBAND_MODEM_MTK_ECCCI (self))) {
        mm_base_modem_at_command (self, rc->cmd, rc->timeout, FALSE,
                                  (GAsyncReadyCallback) radio_command_ready, rc);
        return;
    }

    radio_busy = FALSE;
    if (error)
        g_task_return_new_error (rc->task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "call status unknown: %s", error->message);
    else
        g_task_return_new_error (rc->task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "call list is not empty");
    radio_command_free (rc);
    radio_queue_run ();
}

static void
radio_queue_run (void)
{
    RadioCommand *rc;

    if (radio_busy || !(rc = g_queue_pop_head (&radio_queue)))
        return;
    radio_busy = TRUE;
    if (!rc->attempts++)
        rc->first = g_get_monotonic_time ();
    if (rc->check_calls) {
        mm_base_modem_at_command (MM_BASE_MODEM (g_task_get_source_object (rc->task)), "+CLCC", 5, FALSE,
                                  (GAsyncReadyCallback) radio_check_calls_ready, rc);
        return;
    }
    mm_base_modem_at_command (MM_BASE_MODEM (g_task_get_source_object (rc->task)), rc->cmd, rc->timeout, FALSE,
                              (GAsyncReadyCallback) radio_command_ready, rc);
}

static void
radio_command (MMBaseModem         *self,
               const gchar         *cmd,
               guint                timeout,
               gboolean             check_calls,
               GAsyncReadyCallback  callback,
               gpointer             user_data)
{
    RadioCommand *rc = g_new0 (RadioCommand, 1);

    rc->task = g_task_new (self, NULL, callback, user_data);
    rc->cmd = g_strdup (cmd);
    rc->timeout = timeout;
    rc->check_calls = check_calls;
    g_queue_push_tail (&radio_queue, rc);
    radio_queue_run ();
}

/*****************************************************************************/
/* Power up (Modem interface): packet service set-up, then AT+CFUN=1 */

typedef struct {
    GPtrArray *cmds;
    guint      next;
    gboolean   full_ia;
    guint      ia_form;
    gchar     *erat_restore;
    guint      two_g_polls;
    /* data SIM with the 2G registration: AT+EDALLOW=1 after it */
    gboolean   edallow_deferred;
    gboolean   keep_radio_on;
} PowerUpContext;

static void
power_up_context_free (PowerUpContext *ctx)
{
    g_ptr_array_unref (ctx->cmds);
    g_free (ctx->erat_restore);
    g_free (ctx);
}

static void power_up_step (GTask *task);

static gboolean
modem_power_up_finish (MMIfaceModem  *self,
                       GAsyncResult  *res,
                       GError       **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
radio_on_ready (MMBaseModem  *self,
                GAsyncResult *res,
                GTask        *task)
{
    GError *error = NULL;

    if (!radio_command_finish (self, res, &error)) {
        g_prefix_error (&error, "radio not on: ");
        g_task_return_error (task, error);
    } else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
eiaapn_ready (MMBaseModem  *self,
              GAsyncResult *res,
              GTask        *task)
{
    PowerUpContext    *ctx = g_task_get_task_data (task);
    g_autoptr(GError)  error = NULL;

    if (!mm_base_modem_at_command_finish (self, res, &error)) {
        mm_obj_info (self, "initial attach APN (form %u) refused: %s", ctx->ia_form, error->message);
        if (ctx->ia_form == 0) {
            ctx->ia_form = 1;
            power_up_step (task);
            return;
        }
        mm_obj_warn (self, "initial attach APN not set");
    }
    ctx->ia_form = 2;
    power_up_step (task);
}

/* Dual SIM: the modem refuses AT+EDALLOW=1 on one SIM (CME error 4117) as long
 * as the other SIM still has data allowed. After the data SIM was switched,
 * the new data SIM may run its set-up before the old one sent AT+EDALLOW=0
 * (the phone SIM's ports are probed first): repeat it until the other SIM has
 * given data up (EDALLOW=0 has to reach the old data SIM first). Without it the data SIM never attaches to the packet service. */
#define EDALLOW_RETRY_INTERVAL 3   /* s */
#define EDALLOW_RETRY_MAX      20  /* 60 s */

typedef struct {
    GWeakRef self;
    guint    tries;
} EdallowRetry;

static void edallow_retry_schedule (EdallowRetry *ctx);

static void
edallow_retry_free (EdallowRetry *ctx)
{
    g_weak_ref_clear (&ctx->self);
    g_free (ctx);
}

static void
edallow_retry_ready (MMBaseModem  *self,
                     GAsyncResult *res,
                     EdallowRetry *ctx)
{
    g_autoptr(GError) error = NULL;

    if (mm_base_modem_at_command_finish (self, res, &error)) {
        mm_obj_msg (self, "AT+EDALLOW=1 accepted after %u s (the other SIM gave data up)",
                    ctx->tries * EDALLOW_RETRY_INTERVAL);
        edallow_retry_free (ctx);
        return;
    }
    if (ctx->tries >= EDALLOW_RETRY_MAX) {
        mm_obj_warn (self, "AT+EDALLOW=1 still refused after %u s: %s; no packet service on this SIM",
                     ctx->tries * EDALLOW_RETRY_INTERVAL, error->message);
        edallow_retry_free (ctx);
        return;
    }
    edallow_retry_schedule (ctx);
}

static gboolean
edallow_retry_cb (EdallowRetry *ctx)
{
    MMBroadbandModemMtkEccci *self = g_weak_ref_get (&ctx->self);

    if (!self || data_sim () != self->priv->sim) {
        edallow_retry_free (ctx);
        g_clear_object (&self);
        return G_SOURCE_REMOVE;
    }
    ctx->tries++;
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+EDALLOW=1", 5, FALSE,
                              (GAsyncReadyCallback) edallow_retry_ready, ctx);
    g_object_unref (self);
    return G_SOURCE_REMOVE;
}

static void
edallow_retry_schedule (EdallowRetry *ctx)
{
    g_timeout_add_seconds (EDALLOW_RETRY_INTERVAL, (GSourceFunc) edallow_retry_cb, ctx);
}

static void
edallow_retry_start (MMBaseModem *self)
{
    EdallowRetry *retry = g_new0 (EdallowRetry, 1);

    g_weak_ref_init (&retry->self, self);
    mm_obj_msg (self, "AT+EDALLOW=1 again every %u s until the other SIM gave data up",
                EDALLOW_RETRY_INTERVAL);
    edallow_retry_schedule (retry);
}

static void
setup_command_ready (MMBaseModem  *self,
                     GAsyncResult *res,
                     GTask        *task)
{
    PowerUpContext    *ctx = g_task_get_task_data (task);
    g_autoptr(GError)  error = NULL;
    const gchar       *cmd = g_ptr_array_index (ctx->cmds, ctx->next - 1);
    gboolean           ok;

    ok = is_radio_command (cmd) ? radio_command_finish (self, res, &error)
                                : !!mm_base_modem_at_command_finish (self, res, &error);
    /* a refused step does not stop the set-up */
    if (!ok) {
        mm_obj_warn (self, "modem set-up: AT%s failed: %s", cmd, error->message);
        if (MM_BROADBAND_MODEM_MTK_ECCCI (self)->priv->sim && g_str_equal (cmd, "+EDALLOW=1"))
            edallow_retry_start (self);
    }
    power_up_step (task);
}

static void
eiareg_ready (MMBaseModem  *self,
              GAsyncResult *res,
              GTask        *task)
{
    g_autoptr(GError) error = NULL;

    if (!mm_base_modem_at_command_finish (self, res, &error))
        mm_obj_warn (self, "packet service set-up: AT+EIAREG=1 failed: %s", error->message);
    power_up_step (task);
}

static void
emdver_ready (MMBaseModem  *self,
              GAsyncResult *res,
              GTask        *task)
{
    PowerUpContext *ctx = g_task_get_task_data (task);
    const gchar    *response;
    const gchar    *p;

    response = mm_base_modem_at_command_finish (self, res, NULL);
    /* +EMDVER: "<feature>",<version> lines */
    if (response && (p = strstr (response, "Full IA Parameter Supported")) && (p = strchr (p, ',')))
        ctx->full_ia = (atoi (p + 1) == 1);
    mm_obj_dbg (self, "modem features: full initial attach parameters %s", ctx->full_ia ? "yes" : "no");
    power_up_step (task);
}

/* Interim solution: one registration on 2G after the modem start
 *
 * A 1&1 SIM (home network 262-23, served by the partner network 262-02)
 * was not reachable for calls after every modem start: incoming calls fell
 * back from LTE to 2G and never rang, outgoing ones got no answer from the
 * network on 2G. Once the modem had registered on 2G a single time
 * (AT+ERAT=0 with the radio off, AT+CFUN=1, registration, AT+ERAT back),
 * both worked until the next modem start, also from LTE. This is done
 * here only for SIMs of the networks listed below and,
 * in dual SIM mode, for the phone SIM when netz_telefonkarte=2g-einmal is
 * set, and only once per modem object (modem start, ModemManager start,
 * which includes a switch of the data SIM, new SIM). It is not the default
 * for every phone SIM: while one SIM registers on 2G and returns to LTE,
 * the other SIM missed about half of the calls that came within the first
 * seconds after its own registration (10 of 21 calls missed, none of 12
 * without the 2G registration of the other SIM).
 * AT+ERAT goes back to the value read before (usually 6,4).
 * All radio commands go through the radio queue (see "Radio commands"): in
 * dual SIM mode the end of this registration often falls on the radio
 * switching of the other SIM. If the radio cannot be switched off or the
 * radio access cannot be set back, the SIM stays on 2G only. A data SIM gets
 * data allowed (AT+EDALLOW=1) only after the 2G registration: on 2G its
 * packet service attach was refused, and the data switch must not hold the
 * radio. Costs some seconds at the first power-up. To be removed once the
 * cause is known. */

#define TWO_G_POLLS 30 /* seconds to wait for the 2G registration */
static const gchar *two_g_networks[] = { "26223", NULL };

static gboolean
two_g_needed (MMBroadbandModemMtkEccci *self)
{
    g_autoptr(MMBaseSim)  sim = NULL;
    const gchar          *imsi;
    guint                 i;

    if (self->priv->two_g_done)
        return FALSE;
    if (sim_two_g_once (self))
        return TRUE;
    /* dual SIM with this SIM on 2G only: it registers there anyway */
    if (self->priv->sim && g_str_equal (sim_erat (self), ERAT_2G))
        return FALSE;
    g_object_get (self, MM_IFACE_MODEM_SIM, &sim, NULL);
    if (!sim || !(imsi = mm_gdbus_sim_get_imsi (MM_GDBUS_SIM (sim))))
        return FALSE;
    for (i = 0; two_g_networks[i]; i++)
        if (g_str_has_prefix (imsi, two_g_networks[i]))
            return TRUE;
    return FALSE;
}

static void two_g_finish (GTask *task);

static void
two_g_edallow_ready (MMBaseModem  *self,
                     GAsyncResult *res,
                     GTask        *task)
{
    g_autoptr(GError) error = NULL;

    if (!mm_base_modem_at_command_finish (self, res, &error)) {
        mm_obj_warn (self, "modem set-up: AT+EDALLOW=1 failed: %s", error->message);
        edallow_retry_start (self);
    }
    two_g_finish (task);
}

/* end of the 2G registration: data allowed for a data SIM, then the radio on */
static void
two_g_finish (GTask *task)
{
    MMBaseModem    *self = g_task_get_source_object (task);
    PowerUpContext *ctx = g_task_get_task_data (task);

    if (ctx->edallow_deferred) {
        ctx->edallow_deferred = FALSE;
        mm_base_modem_at_command (self, "+EDALLOW=1", 10, FALSE, (GAsyncReadyCallback) two_g_edallow_ready, task);
        return;
    }
    if (ctx->keep_radio_on) {
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    radio_command (self, "+CFUN=1", 20, FALSE, (GAsyncReadyCallback) radio_on_ready, task);
}

static void
two_g_erat_restore_ready (MMBaseModem  *self,
                          GAsyncResult *res,
                          GTask        *task)
{
    PowerUpContext    *ctx = g_task_get_task_data (task);
    g_autoptr(GError)  error = NULL;

    if (!radio_command_finish (self, res, &error))
        mm_obj_warn (self, "2G registration: radio access not set back (%s), stays at 2G", error->message);
    else
        mm_obj_msg (self, "2G registration: radio access back to %s", ctx->erat_restore);
    two_g_finish (task);
}

static void
two_g_radio_off_ready (MMBaseModem  *self,
                       GAsyncResult *res,
                       GTask        *task)
{
    PowerUpContext    *ctx = g_task_get_task_data (task);
    g_autoptr(GError)  error = NULL;
    g_autofree gchar  *cmd = NULL;

    /* AT+ERAT only with the radio off */
    if (!radio_command_finish (self, res, &error)) {
        mm_obj_warn (self, "2G registration: radio not off (%s), radio access stays at 2G", error->message);
        ctx->keep_radio_on = g_error_matches (error, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE);
        two_g_finish (task);
        return;
    }
    cmd = g_strdup_printf ("+ERAT=%s", ctx->erat_restore);
    radio_command (self, cmd, 10, FALSE, (GAsyncReadyCallback) two_g_erat_restore_ready, task);
}

static void two_g_poll (GTask *task);

static void
two_g_restore (GTask *task)
{
    radio_command (MM_BASE_MODEM (g_task_get_source_object (task)), "+CFUN=4", 20, TRUE,
                   (GAsyncReadyCallback) two_g_radio_off_ready, task);
}

static gboolean
two_g_poll_cb (GTask *task)
{
    two_g_poll (task);
    return G_SOURCE_REMOVE;
}

/* The registration is read with AT+COPS? ("+COPS: <mode>,<format>,"<operator>",<act>" once registered,
 * "+COPS: <mode>" before): the generic code takes +CREG lines as unsolicited messages, also replies
 * to AT+CREG?. */
static void
two_g_cops_ready (MMBaseModem  *self,
                  GAsyncResult *res,
                  GTask        *task)
{
    PowerUpContext *ctx = g_task_get_task_data (task);
    const gchar    *response;
    const gchar    *p;

    response = mm_base_modem_at_command_finish (self, res, NULL);
    if (response && (p = strstr (response, "+COPS:")) && strchr (p, '"')) {
        mm_obj_info (self, "2G registration: registered after %u s", ctx->two_g_polls);
        two_g_restore (task);
        return;
    }
    if (++ctx->two_g_polls >= TWO_G_POLLS) {
        mm_obj_warn (self, "2G registration: not registered within %u s", TWO_G_POLLS);
        two_g_restore (task);
        return;
    }
    g_timeout_add_seconds (1, (GSourceFunc) two_g_poll_cb, task);
}

static void
two_g_poll (GTask *task)
{
    mm_base_modem_at_command (MM_BASE_MODEM (g_task_get_source_object (task)), "+COPS?", 5, FALSE,
                              (GAsyncReadyCallback) two_g_cops_ready, task);
}

static void
two_g_radio_on_2g_ready (MMBaseModem  *self,
                         GAsyncResult *res,
                         GTask        *task)
{
    g_autoptr(GError) error = NULL;

    if (!radio_command_finish (self, res, &error)) {
        mm_obj_warn (self, "2G registration: radio not on: %s", error->message);
        two_g_restore (task);
        return;
    }
    two_g_poll (task);
}

static void
two_g_erat0_ready (MMBaseModem  *self,
                   GAsyncResult *res,
                   GTask        *task)
{
    g_autoptr(GError) error = NULL;

    if (!radio_command_finish (self, res, &error)) {
        mm_obj_warn (self, "2G registration: AT+ERAT=0 failed (%s), skipped", error->message);
        two_g_finish (task);
        return;
    }
    radio_command (self, "+CFUN=1", 20, FALSE, (GAsyncReadyCallback) two_g_radio_on_2g_ready, task);
}

static void
two_g_erat_query_ready (MMBaseModem  *self,
                        GAsyncResult *res,
                        GTask        *task)
{
    PowerUpContext *ctx = g_task_get_task_data (task);
    const gchar    *response;
    const gchar    *p;
    guint           f[4];

    /* +ERAT: <current>,<gprs status>,<rat>,<preferred rat> */
    response = mm_base_modem_at_command_finish (self, res, NULL);
    if (!response || !(p = strstr (response, "+ERAT:")) ||
        sscanf (p + 6, " %u , %u , %u , %u", &f[0], &f[1], &f[2], &f[3]) != 4) {
        mm_obj_warn (self, "2G registration: radio access setting not readable, skipped");
        two_g_finish (task);
        return;
    }
    ctx->erat_restore = g_strdup_printf ("%u,%u", f[2], f[3]);
    radio_command (self, "+ERAT=0", 10, FALSE, (GAsyncReadyCallback) two_g_erat0_ready, task);
}

static void
two_g_start (GTask *task)
{
    MMBroadbandModemMtkEccci *self = g_task_get_source_object (task);

    self->priv->two_g_done = TRUE;
    mm_obj_msg (self, "SIM needs one registration on 2G after the modem start (interim solution)");
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+ERAT?", 5, FALSE,
                              (GAsyncReadyCallback) two_g_erat_query_ready, task);
}

static void
power_up_step (GTask *task)
{
    MMBroadbandModemMtkEccci *self = g_task_get_source_object (task);
    PowerUpContext           *ctx = g_task_get_task_data (task);
    g_autofree gchar         *cmd = NULL;
    gboolean                  full;

    if (ctx->next < ctx->cmds->len) {
        const gchar *next = g_ptr_array_index (ctx->cmds, ctx->next++);

        if (is_radio_command (next))
            radio_command (MM_BASE_MODEM (self), next, 10, FALSE, (GAsyncReadyCallback) setup_command_ready, task);
        else
            mm_base_modem_at_command (MM_BASE_MODEM (self), next, 10, FALSE,
                                      (GAsyncReadyCallback) setup_command_ready, task);
        return;
    }
    if (ctx->ia_form < 2) {
        /* the form the modem announced first, the other one as fallback */
        full = ctx->full_ia ? (ctx->ia_form == 0) : (ctx->ia_form == 1);
        if (full)
            cmd = g_strdup_printf ("+EIAAPN=\"%s\",0,\"%s\",\"%s\",0,\"\",\"\"",
                                   self->priv->ia_apn, self->priv->ia_protocol, self->priv->ia_protocol);
        else
            cmd = g_strdup_printf ("+EIAAPN=\"%s\",0", self->priv->ia_apn);
        mm_base_modem_at_command (MM_BASE_MODEM (self), cmd, 10, FALSE,
                                  (GAsyncReadyCallback) eiaapn_ready, task);
        return;
    }
    if (ctx->ia_form == 2) {
        ctx->ia_form = 3;
        mm_base_modem_at_command (MM_BASE_MODEM (self), "+EIAREG=1", 5, FALSE,
                                  (GAsyncReadyCallback) eiareg_ready, task);
        return;
    }
    self->priv->table_loaded = TRUE;
    mm_obj_info (self, "packet service set up: attach APN '%s' (%s)",
                 mm_log_str_personal_info (self->priv->ia_apn), self->priv->ia_protocol);
    if (two_g_needed (self)) {
        two_g_start (task);
        return;
    }
    two_g_finish (task);
}

static void
modem_power_up (MMIfaceModem        *_self,
                GAsyncReadyCallback  callback,
                gpointer             user_data)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (_self);
    PowerUpContext           *ctx;
    GPtrArray                *table;
    GTask                    *task;
    guint                     i;

    task = g_task_new (self, NULL, callback, user_data);
    ctx = g_new0 (PowerUpContext, 1);
    g_task_set_task_data (task, ctx, (GDestroyNotify) power_up_context_free);

    /* the attach APN of the SIM is read again at every power-up */
    load_attach_settings (self);
    g_clear_pointer (&self->priv->table_extra, mm_broadband_modem_mtk_eccci_apn_entry_free);
    g_clear_pointer (&self->priv->table_ims, mm_broadband_modem_mtk_eccci_apn_entry_free);
    self->priv->table_loaded = FALSE;
    self->priv->table_dirty = FALSE;

    ctx->cmds = g_ptr_array_new_with_free_func (g_free);
    /* Call set-up before the radio goes on: no auto answer, call waiting,
     * all call progress reports, approval of incoming calls by the host
     * (+EAIC, handled above), speech codec reports, emergency call settings.
     * AT+ECFGSET="disable_cs_call","0", AT+CMOD=0 and AT+CMUT=0 are refused
     * by this modem (ERROR, and the key "disable_cs_call" does not exist in
     * AT+ECFGGET): left out, they change nothing. */
    g_ptr_array_add (ctx->cmds, g_strdup ("S0=0"));
    g_ptr_array_add (ctx->cmds, g_strdup ("+CCWA=1"));
    g_ptr_array_add (ctx->cmds, g_strdup ("+ECPI=4294967295"));
    g_ptr_array_add (ctx->cmds, g_strdup ("+EAIC=2"));
    g_ptr_array_add (ctx->cmds, g_strdup ("+EVOCD=1"));
    g_ptr_array_add (ctx->cmds, g_strdup ("+ECCP=1"));
    g_ptr_array_add (ctx->cmds, g_strdup ("+EECCFC=1"));
    /* Emergency number list (+CEN1/+CEN2) and emergency bearer support (+CNEMS1) reports are not asked for;
     * the modem sends them after each return to LTE, e.g. right after a call, and wakes the system with them */
    g_ptr_array_add (ctx->cmds, g_strdup ("+CEN=0"));
    g_ptr_array_add (ctx->cmds, g_strdup ("+CNEM=0"));
    if (!self->priv->sim) {
        g_ptr_array_add (ctx->cmds, g_strdup ("+ECNCFG=1,0,,0"));
        g_ptr_array_add (ctx->cmds, g_strdup ("+EDALLOW=2,1"));
    } else {
        /* Dual SIM, on the channels of each SIM: data allowed
         * (AT+EDALLOW=1) and mobile data on (AT+ECNCFG=1,...) only for the data SIM, data not
         * allowed and mobile data off for the other one; the choice itself (AT+EDALLOW=2,<slot>)
         * goes on the channel of SIM 1, whichever SIM is the data SIM (AT+EDALLOW=2,2
         * on SIM 1). Network mode of this SIM: its radio is still off here. */
        guint ds = data_sim ();

        /* a data SIM that registers on 2G first gets data allowed after that (see two_g_finish()) */
        ctx->edallow_deferred = (ds == self->priv->sim && two_g_needed (self));
        if (!ctx->edallow_deferred)
            g_ptr_array_add (ctx->cmds, g_strdup_printf ("+EDALLOW=%u", ds == self->priv->sim ? 1 : 0));
        g_ptr_array_add (ctx->cmds, g_strdup (ds == self->priv->sim ? "+ECNCFG=1,0,,0" : "+ECNCFG=0,0,,0"));
        if (self->priv->sim == 1)
            g_ptr_array_add (ctx->cmds, g_strdup_printf ("+EDALLOW=2,%u", ds));
        g_ptr_array_add (ctx->cmds, g_strdup_printf ("+ERAT=%s", sim_erat (self)));
        mm_obj_info (self, "dual SIM: SIM %u, %s SIM, radio access %s", self->priv->sim,
                     ds == self->priv->sim ? "data" : "phone", sim_erat (self));
    }
    table = apn_table_commands (self, NULL, NULL);
    for (i = 0; i < table->len; i++)
        g_ptr_array_add (ctx->cmds, g_strdup (g_ptr_array_index (table, i)));
    g_ptr_array_unref (table);

    mm_base_modem_at_command (MM_BASE_MODEM (self), "+EMDVER?", 5, TRUE,
                              (GAsyncReadyCallback) emdver_ready, task);
}

/*****************************************************************************/
/* Initialization: flight mode when ModemManager takes the modem
 *
 * The radio follows the enabled state of the modem in ModemManager (and so
 * the WWAN setting of NetworkManager). Whatever state the modem came up
 * with, it starts in flight mode (AT+CFUN=4) until ModemManager enables it,
 * unless a call is running or its status is unknown. */

static gpointer
initialization_started_finish (MMBroadbandModem  *self,
                               GAsyncResult      *res,
                               GError           **error)
{
    return g_task_propagate_pointer (G_TASK (res), error);
}

static void
init_flight_mode_ready (MMBaseModem  *self,
                        GAsyncResult *res,
                        GTask        *task)
{
    g_autoptr(GError) error = NULL;

    if (!radio_command_finish (self, res, &error)) {
        mm_obj_warn (self, "couldn't switch to flight mode: %s", error->message);
        /* The flight mode would have deactivated the PDNs a previous
         * ModemManager left active. */
        MM_BROADBAND_MODEM_MTK_ECCCI (self)->priv->pdn_inherited = TRUE;
        MM_BROADBAND_MODEM_MTK_ECCCI (self)->priv->pdn_inherited_ims = TRUE;
    } else
        mm_obj_dbg (self, "flight mode until the modem is enabled");
    g_task_return_pointer (task, g_task_get_task_data (task), NULL);
    g_object_unref (task);
}

static void
init_cfun_ready (MMBaseModem  *self,
                 GAsyncResult *res,
                 GTask        *task)
{
    const gchar *response;
    guint        cfun = G_MAXUINT;

    response = mm_base_modem_at_command_finish (self, res, NULL);
    if (response && g_str_has_prefix (response, "+CFUN:"))
        mm_get_uint_from_str (mm_strip_tag (response, "+CFUN:"), &cfun);
    /* The modem boots with AT+CFUN=0: minimum functionality, SIM powered off
     * (AT+CPIN? answers +CME ERROR: 14). Only flight mode keeps the SIM
     * reachable, so everything but 4 is switched to it. */
    if (cfun == 4) {
        g_task_return_pointer (task, g_task_get_task_data (task), NULL);
        g_object_unref (task);
        return;
    }
    radio_command (self, "+CFUN=4", 20, cfun != 0, (GAsyncReadyCallback) init_flight_mode_ready, task);
}

static void
parent_initialization_started_ready (MMBroadbandModem *self,
                                     GAsyncResult     *res,
                                     GTask            *task)
{
    GError   *error = NULL;
    gpointer  parent_ctx;

    parent_ctx = MM_BROADBAND_MODEM_CLASS (mm_broadband_modem_mtk_eccci_parent_class)->initialization_started_finish (self, res, &error);
    if (error) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    /* the parent's context is handed back unchanged */
    g_task_set_task_data (task, parent_ctx, NULL);
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+CFUN?", 5, FALSE,
                              (GAsyncReadyCallback) init_cfun_ready, task);
}

static void
initialization_started (MMBroadbandModem    *self,
                        GAsyncReadyCallback  callback,
                        gpointer             user_data)
{
    MM_BROADBAND_MODEM_CLASS (mm_broadband_modem_mtk_eccci_parent_class)->initialization_started (
        self,
        (GAsyncReadyCallback) parent_initialization_started_ready,
        g_task_new (self, NULL, callback, user_data));
}

/*****************************************************************************/
/* SMS part of the modem: retry the messaging checks while it is not ready */

typedef struct {
    guint    tries;
    gboolean storages;
    GArray  *mem1, *mem2, *mem3;
} SmsReadyContext;

static void
sms_ready_context_free (SmsReadyContext *ctx)
{
    g_clear_pointer (&ctx->mem1, g_array_unref);
    g_clear_pointer (&ctx->mem2, g_array_unref);
    g_clear_pointer (&ctx->mem3, g_array_unref);
    g_free (ctx);
}

static void sms_ready_run (GTask *task);

static gboolean
sms_ready_retry_cb (GTask *task)
{
    sms_ready_run (task);
    return G_SOURCE_REMOVE;
}

static void
sms_ready_parent_ready (MMIfaceModemMessaging *self,
                        GAsyncResult          *res,
                        GTask                 *task)
{
    SmsReadyContext *ctx = g_task_get_task_data (task);
    GError          *error = NULL;
    gboolean         ok;

    if (ctx->storages)
        ok = iface_modem_messaging_parent->load_supported_storages_finish (self, res, &ctx->mem1, &ctx->mem2,
                                                                          &ctx->mem3, &error);
    else
        ok = iface_modem_messaging_parent->check_support_finish (self, res, &error);
    if (ok) {
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    if (++ctx->tries < SMS_READY_TRIES &&
        !g_error_matches (error, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED)) {
        mm_obj_dbg (self, "SMS part not ready (%s), trying again in %u s",
                    error ? error->message : "unsupported", SMS_READY_INTERVAL);
        g_clear_error (&error);
        g_timeout_add_seconds (SMS_READY_INTERVAL, (GSourceFunc) sms_ready_retry_cb, task);
        return;
    }
    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, FALSE);
    g_object_unref (task);
}

static void
sms_ready_run (GTask *task)
{
    MMIfaceModemMessaging *self = g_task_get_source_object (task);
    SmsReadyContext       *ctx = g_task_get_task_data (task);

    g_clear_pointer (&ctx->mem1, g_array_unref);
    g_clear_pointer (&ctx->mem2, g_array_unref);
    g_clear_pointer (&ctx->mem3, g_array_unref);
    if (ctx->storages)
        iface_modem_messaging_parent->load_supported_storages (self, (GAsyncReadyCallback) sms_ready_parent_ready, task);
    else
        iface_modem_messaging_parent->check_support (self, (GAsyncReadyCallback) sms_ready_parent_ready, task);
}

static void
sms_ready_start (MMIfaceModemMessaging *self,
                 gboolean               storages,
                 GAsyncReadyCallback    callback,
                 gpointer               user_data)
{
    SmsReadyContext *ctx;
    GTask           *task;

    task = g_task_new (self, NULL, callback, user_data);
    ctx = g_new0 (SmsReadyContext, 1);
    ctx->storages = storages;
    g_task_set_task_data (task, ctx, (GDestroyNotify) sms_ready_context_free);
    sms_ready_run (task);
}

static gboolean
messaging_check_support_finish (MMIfaceModemMessaging  *self,
                                GAsyncResult           *res,
                                GError                **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
messaging_check_support (MMIfaceModemMessaging *self,
                         GAsyncReadyCallback    callback,
                         gpointer               user_data)
{
    sms_ready_start (self, FALSE, callback, user_data);
}

static gboolean
messaging_load_supported_storages_finish (MMIfaceModemMessaging  *self,
                                          GAsyncResult           *res,
                                          GArray                **mem1,
                                          GArray                **mem2,
                                          GArray                **mem3,
                                          GError                **error)
{
    SmsReadyContext *ctx = g_task_get_task_data (G_TASK (res));

    if (!g_task_propagate_boolean (G_TASK (res), error))
        return FALSE;
    *mem1 = g_steal_pointer (&ctx->mem1);
    *mem2 = g_steal_pointer (&ctx->mem2);
    *mem3 = g_steal_pointer (&ctx->mem3);
    return TRUE;
}

static void
messaging_load_supported_storages (MMIfaceModemMessaging *self,
                                   GAsyncReadyCallback    callback,
                                   gpointer               user_data)
{
    sms_ready_start (self, TRUE, callback, user_data);
}

/*****************************************************************************/
/* Create bearer (Modem interface) */

static MMBaseBearer *
modem_create_bearer_finish (MMIfaceModem  *self,
                            GAsyncResult  *res,
                            GError       **error)
{
    return g_task_propagate_pointer (G_TASK (res), error);
}

static void
bearer_new_ready (GObject      *source,
                  GAsyncResult *res,
                  GTask        *task)
{
    MMBaseBearer *bearer;
    GError       *error = NULL;

    bearer = mm_broadband_bearer_mtk_eccci_new_finish (res, &error);
    if (!bearer)
        g_task_return_error (task, error);
    else
        g_task_return_pointer (task, bearer, g_object_unref);
    g_object_unref (task);
}

/*****************************************************************************/
/* Data SIM (dual SIM)
 *
 * Only the data SIM owns the network ports. An activation on another
 * modem can be an automatic retry. Never change roles from this path.
 *
 * A bearer for IMS (APN type ims and nothing else) is there on both SIMs: the
 * modem allows its PDN also on the SIM without data (AT+EDALLOW=0), and the
 * bearer uses the net port and the network channels at the modem object of
 * the data SIM. */

static void
call_running_cb (MMBaseCall *call,
                 gboolean   *busy)
{
    if (mm_base_call_get_state (call) != MM_CALL_STATE_TERMINATED)
        *busy = TRUE;
}

static gboolean
call_running (MMBroadbandModemMtkEccci *self)
{
    g_autoptr(MMCallList) list = NULL;
    gboolean              busy = FALSE;

    g_object_get (self, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
    if (list)
        mm_call_list_foreach (list, (MMCallListForeachFunc) call_running_cb, &busy);
    return busy;
}

static void
modem_create_bearer (MMIfaceModem        *self,
                     MMBearerProperties  *props,
                     GAsyncReadyCallback  callback,
                     gpointer             user_data)
{
    MMBroadbandModemMtkEccci *modem = MM_BROADBAND_MODEM_MTK_ECCCI (self);
    MMBearerApnType           apn_type = mm_bearer_properties_get_apn_type (props);

    if ((apn_type & MM_BEARER_APN_TYPE_IMS) && apn_type != MM_BEARER_APN_TYPE_IMS) {
        g_task_report_new_error (self, callback, user_data, modem_create_bearer,
                                 MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                                 "a bearer for IMS cannot have other APN types");
        return;
    }
    /* dual SIM: only the data SIM has the net ports */
    if (modem->priv->sim && modem->priv->sim != data_sim () && apn_type != MM_BEARER_APN_TYPE_IMS) {
        g_task_report_new_error (self, callback, user_data, modem_create_bearer,
                                 MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                                 "SIM %u is not the data SIM (slot %u)",
                                 modem->priv->sim, data_sim ());
        return;
    }
    mm_obj_dbg (self, "creating MTK ECCCI bearer...");
    mm_broadband_bearer_mtk_eccci_new (MM_BROADBAND_MODEM (self),
                                       props,
                                       NULL, /* cancellable */
                                       (GAsyncReadyCallback) bearer_new_ready,
                                       g_task_new (self, NULL, callback, user_data));
}

/*****************************************************************************/
/* Packet service attach (3GPP interface). Simple.Connect (NetworkManager,
 * "Mobile Daten" in the settings) waits for the packet service and asks for an
 * attach before it creates a bearer. The SIM that is not the data SIM never
 * attaches (AT+EDALLOW=0). Reject the retry without sending AT+CGATT=1
 * or requesting a role change. */

static gboolean
modem_3gpp_set_packet_service_state_finish (MMIfaceModem3gpp  *self,
                                            GAsyncResult      *res,
                                            GError           **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
parent_set_packet_service_state_ready (MMIfaceModem3gpp *self,
                                       GAsyncResult     *res,
                                       GTask            *task)
{
    GError *error = NULL;

    if (!iface_modem_3gpp_parent->set_packet_service_state_finish (self, res, &error))
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
modem_3gpp_set_packet_service_state (MMIfaceModem3gpp              *self,
                                     MMModem3gppPacketServiceState  state,
                                     GAsyncReadyCallback            callback,
                                     gpointer                       user_data)
{
    MMBroadbandModemMtkEccci *modem = MM_BROADBAND_MODEM_MTK_ECCCI (self);
    GTask                    *task = g_task_new (self, NULL, callback, user_data);

    if (modem->priv->sim && modem->priv->sim != data_sim () &&
        state == MM_MODEM_3GPP_PACKET_SERVICE_STATE_ATTACHED) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                                 "SIM %u is not the data SIM (slot %u)",
                                 modem->priv->sim, data_sim ());
        g_object_unref (task);
        return;
    }
    iface_modem_3gpp_parent->set_packet_service_state (self, state,
                                                       (GAsyncReadyCallback) parent_set_packet_service_state_ready,
                                                       task);
}

/*****************************************************************************/
/* Model (Modem interface): dual SIM adds the slot to the model of SIM 2, so
 * that the two modem objects can be told apart where a program shows the
 * model. ModemManager builds the device identifier from the model (and the
 * IMEI of the SIM's channel), so it stays the same for a slot whichever SIM
 * is the data SIM, and the modem object of SIM 1 keeps the identifier of the
 * single SIM modem. A NetworkManager connection bound to it with
 * gsm.device-id (lisbon-modem datensim sets it) is never tried on the other
 * modem object (gsm.sim-id is not enough: NetworkManager may start the
 * connection before it has read the SIM of a new modem, and then tries no
 * other modem). */

static gchar *
modem_load_model_finish (MMIfaceModem  *self,
                         GAsyncResult  *res,
                         GError       **error)
{
    return g_task_propagate_pointer (G_TASK (res), error);
}

static void
parent_load_model_ready (MMIfaceModem *_self,
                         GAsyncResult *res,
                         GTask        *task)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (_self);
    GError                   *error = NULL;
    gchar                    *model;

    model = iface_modem_parent->load_model_finish (_self, res, &error);
    if (!model) {
        g_task_return_error (task, error);
    } else if (self->priv->sim != 2) {
        g_task_return_pointer (task, model, g_free);
    } else {
        g_task_return_pointer (task, g_strdup_printf ("%s (SIM %u)", model, self->priv->sim), g_free);
        g_free (model);
    }
    g_object_unref (task);
}

static void
modem_load_model (MMIfaceModem        *self,
                  GAsyncReadyCallback  callback,
                  gpointer             user_data)
{
    iface_modem_parent->load_model (self, (GAsyncReadyCallback) parent_load_model_ready,
                                    g_task_new (self, NULL, callback, user_data));
}

/*****************************************************************************/
/* SIM slots (Modem interface): in dual SIM mode each modem object serves
 * exactly one of the two slots, also while the slot is empty. The SIM slot
 * list has both slots, the SIM object of this modem object in its own slot
 * (none while it is empty) and none in the other one, which belongs to the
 * other modem object; the own slot is the primary slot. Clients can show the slot number this way and list every SIM once.
 * The primary slot cannot be changed (no set_primary_sim_slot). Single SIM
 * mode has no slot list: which slot holds the card is not known here. */

#define SIM_SLOT_COUNT 2

static void
sim_slot_free (MMBaseSim *sim)
{
    if (sim)
        g_object_unref (sim);
}

static gboolean
modem_load_sim_slots_finish (MMIfaceModem  *self,
                             GAsyncResult  *res,
                             GPtrArray    **sim_slots,
                             guint         *primary_sim_slot,
                             GError       **error)
{
    GPtrArray *slots;

    slots = g_task_propagate_pointer (G_TASK (res), error);
    if (!slots)
        return FALSE;
    if (primary_sim_slot)
        *primary_sim_slot = MM_BROADBAND_MODEM_MTK_ECCCI (self)->priv->sim;
    if (sim_slots)
        *sim_slots = slots;
    else
        g_ptr_array_unref (slots);
    return TRUE;
}

/* The source object of the result is the new SIM (async initable), not
 * the modem. */
static void
parent_create_sim_ready (GObject      *source,
                         GAsyncResult *res,
                         GTask        *task)
{
    MMBroadbandModemMtkEccci *self = g_task_get_source_object (task);
    GError                   *error = NULL;
    MMBaseSim                *sim;
    GPtrArray                *slots;
    guint                     i;

    /* an empty slot (no SIM object) is still the slot of this modem object */
    sim = iface_modem_parent->create_sim_finish (MM_IFACE_MODEM (self), res, &error);
    if (!sim) {
        mm_obj_dbg (self, "no SIM in slot %u: %s", self->priv->sim, error->message);
        g_clear_error (&error);
    }
    slots = g_ptr_array_new_full (SIM_SLOT_COUNT, (GDestroyNotify) sim_slot_free);
    for (i = 1; i <= SIM_SLOT_COUNT; i++)
        g_ptr_array_add (slots, (sim && i == self->priv->sim) ? g_object_ref (sim) : NULL);
    g_clear_object (&sim);
    g_task_return_pointer (task, slots, (GDestroyNotify) g_ptr_array_unref);
    g_object_unref (task);
}

/* an empty slot gets no SIM object: AT+CPIN? answers +CME ERROR: 10 (SIM not inserted) */
static void
sim_slots_cpin_ready (MMBaseModem  *_self,
                      GAsyncResult *res,
                      GTask        *task)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (_self);
    g_autoptr(GError)         error = NULL;
    GPtrArray                *slots;
    guint                     i;

    if (mm_base_modem_at_command_finish (_self, res, &error) ||
        !g_error_matches (error, MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_SIM_NOT_INSERTED)) {
        iface_modem_parent->create_sim (MM_IFACE_MODEM (self), (GAsyncReadyCallback) parent_create_sim_ready, task);
        return;
    }
    mm_obj_info (self, "SIM slot %u is empty", self->priv->sim);
    slots = g_ptr_array_new_full (SIM_SLOT_COUNT, (GDestroyNotify) sim_slot_free);
    for (i = 1; i <= SIM_SLOT_COUNT; i++)
        g_ptr_array_add (slots, NULL);
    g_task_return_pointer (task, slots, (GDestroyNotify) g_ptr_array_unref);
    g_object_unref (task);
}

static void
modem_load_sim_slots (MMIfaceModem        *_self,
                      GAsyncReadyCallback  callback,
                      gpointer             user_data)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (_self);

    if (!self->priv->sim || self->priv->sim > SIM_SLOT_COUNT) {
        g_task_report_new_error (self, callback, user_data, modem_load_sim_slots,
                                 MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                                 "single SIM mode: SIM slot not known");
        return;
    }
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+CPIN?", 5, FALSE,
                              (GAsyncReadyCallback) sim_slots_cpin_ready,
                              g_task_new (self, NULL, callback, user_data));
}

#if defined WITH_SUSPEND_RESUME
/* Resume synchronization: ModemManager takes a failed modem without SIM for a
 * modem with a new SIM (unlock state unknown) and probes it again at every
 * resume, also while the slot stays empty. The modem object of an empty slot
 * stays as it is while AT+CPIN? reports no SIM; with a SIM it is synchronized
 * (and probed again) as usual. */

static gboolean
modem_sync_finish (MMBaseModem   *self,
                   GAsyncResult  *res,
                   GError       **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
parent_sync_ready (MMBaseModem  *self,
                   GAsyncResult *res,
                   GTask        *task)
{
    GError *error = NULL;

    if (!MM_BASE_MODEM_CLASS (mm_broadband_modem_mtk_eccci_parent_class)->sync_finish (self, res, &error))
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
sync_cpin_ready (MMBaseModem  *self,
                 GAsyncResult *res,
                 GTask        *task)
{
    g_autoptr(GError) error = NULL;

    if (!mm_base_modem_at_command_finish (self, res, &error) &&
        g_error_matches (error, MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_SIM_NOT_INSERTED)) {
        mm_obj_dbg (self, "SIM slot still empty, nothing to synchronize");
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    MM_BASE_MODEM_CLASS (mm_broadband_modem_mtk_eccci_parent_class)->sync (
        self, g_task_get_cancellable (task), (GAsyncReadyCallback) parent_sync_ready, task);
}

static void
modem_sync (MMBaseModem         *self,
            GCancellable        *cancellable,
            GAsyncReadyCallback  callback,
            gpointer             user_data)
{
    g_autoptr(MMBaseSim) sim = NULL;
    MMModemState         state = MM_MODEM_STATE_UNKNOWN;
    GTask               *task = g_task_new (self, cancellable, callback, user_data);

    g_object_get (self, MM_IFACE_MODEM_SIM, &sim, MM_IFACE_MODEM_STATE, &state, NULL);
    if (sim || state != MM_MODEM_STATE_FAILED) {
        MM_BASE_MODEM_CLASS (mm_broadband_modem_mtk_eccci_parent_class)->sync (
            self, cancellable, (GAsyncReadyCallback) parent_sync_ready, task);
        return;
    }
    mm_base_modem_at_command (self, "+CPIN?", 5, FALSE, (GAsyncReadyCallback) sync_cpin_ready, task);
}
#endif

/*****************************************************************************/
/* Register in network (3GPP interface): wait for the network
 *
 * A connection (simple connect) first makes sure the modem is registered.
 * The generic step sends AT+COPS=0 and gives up when that fails; the modem
 * refuses it while it has no network (seen as "Network timeout" within
 * milliseconds of the connection request). NetworkManager then used up its
 * four attempts in under a second and left mobile data off for five
 * minutes, also after the network was back seconds later. The modem looks
 * for the network by itself; a data connection need not re-select it.
 *
 * So for automatic registration AT+COPS=0 is only sent when the modem is not
 * in automatic mode already (AT+COPS?), a refusal is only logged, and the
 * step then waits up to REGISTER_WAIT seconds for the registration the
 * modem reports by itself. A connection requested while the network is
 * gone completes as soon as the modem is registered again. Registration to
 * a given operator stays the generic one. */

#define REGISTER_WAIT 150 /* seconds; NetworkManager waits 200 s for a connection */

static gboolean
modem_3gpp_register_in_network_finish (MMIfaceModem3gpp  *self,
                                       GAsyncResult      *res,
                                       GError           **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
parent_register_in_network_ready (MMIfaceModem3gpp *self,
                                  GAsyncResult     *res,
                                  GTask            *task)
{
    GError *error = NULL;

    if (!iface_modem_3gpp_parent->register_in_network_finish (self, res, &error))
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static gboolean
registered_now (MMBroadbandModemMtkEccci *self)
{
    MMModem3gppRegistrationState state = MM_MODEM_3GPP_REGISTRATION_STATE_UNKNOWN;

    g_object_get (self, MM_IFACE_MODEM_3GPP_REGISTRATION_STATE, &state, NULL);
    return mm_modem_3gpp_registration_state_is_registered (state);
}

static gboolean
register_wait_cb (GTask *task)
{
    MMBroadbandModemMtkEccci *self = g_task_get_source_object (task);
    GTimer                   *timer = g_task_get_task_data (task);

    if (g_task_return_error_if_cancelled (task)) {
        g_object_unref (task);
        return G_SOURCE_REMOVE;
    }
    if (registered_now (self)) {
        mm_obj_info (self, "registered again after %.0f s", g_timer_elapsed (timer, NULL));
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return G_SOURCE_REMOVE;
    }
    if (g_timer_elapsed (timer, NULL) >= REGISTER_WAIT) {
        /* the registration checks that follow report the failure */
        mm_obj_info (self, "no network for %u s", REGISTER_WAIT);
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static void
register_wait (GTask *task)
{
    MMBroadbandModemMtkEccci *self = g_task_get_source_object (task);

    if (registered_now (self)) {
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    mm_obj_info (self, "not registered: waiting up to %u s for the network", REGISTER_WAIT);
    g_task_set_task_data (task, g_timer_new (), (GDestroyNotify) g_timer_destroy);
    g_timeout_add_seconds (1, (GSourceFunc) register_wait_cb, task);
}

static void
cops_auto_ready (MMBaseModem  *self,
                 GAsyncResult *res,
                 GTask        *task)
{
    g_autoptr(GError) error = NULL;

    if (!mm_base_modem_at_command_finish (self, res, &error))
        mm_obj_info (self, "automatic network selection (AT+COPS=0) refused: %s", error->message);
    register_wait (task);
}

static void
cops_mode_ready (MMBaseModem  *self,
                 GAsyncResult *res,
                 GTask        *task)
{
    const gchar *response;
    const gchar *p;

    response = mm_base_modem_at_command_finish (self, res, NULL);
    if (response && (p = strstr (response, "+COPS:"))) {
        p += 6;
        while (*p == ' ')
            p++;
        if (*p == '0' && (p[1] == ',' || p[1] == '\0' || p[1] == '\r' || p[1] == '\n')) {
            mm_obj_dbg (self, "automatic network selection already set");
            register_wait (task);
            return;
        }
    }
    mm_base_modem_at_command (self, "+COPS=0", 120, FALSE, (GAsyncReadyCallback) cops_auto_ready, task);
}

static void
modem_3gpp_register_in_network (MMIfaceModem3gpp    *self,
                                const gchar         *operator_id,
                                GCancellable        *cancellable,
                                GAsyncReadyCallback  callback,
                                gpointer             user_data)
{
    GTask *task;

    task = g_task_new (self, cancellable, callback, user_data);
    if (operator_id && operator_id[0]) {
        iface_modem_3gpp_parent->register_in_network (self, operator_id, cancellable,
                                                      (GAsyncReadyCallback) parent_register_in_network_ready,
                                                      task);
        return;
    }
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+COPS?", 10, FALSE,
                              (GAsyncReadyCallback) cops_mode_ready, task);
}

/*****************************************************************************/
/* Power down (Modem interface)
 *
 * The generic modem has no low power step, so disabling the modem (WWAN off
 * in NetworkManager, flight mode in the user interface) left the radio on and
 * registered. AT+CFUN=4 is the flight mode the modem starts in. */

static gboolean
modem_power_down_finish (MMIfaceModem  *self,
                         GAsyncResult  *res,
                         GError       **error)
{
    return radio_command_finish (MM_BASE_MODEM (self), res, error);
}

static void
modem_power_down (MMIfaceModem        *self,
                  GAsyncReadyCallback  callback,
                  gpointer             user_data)
{
    MMModemState state = MM_MODEM_STATE_UNKNOWN;

    /* Updating the initial EPS bearer temporarily powers down an enabled
     * modem. Explicit disable has its own call teardown in ModemManager. */
    g_object_get (self, MM_IFACE_MODEM_STATE, &state, NULL);
    radio_command (MM_BASE_MODEM (self), "+CFUN=4", 20,
                   state != MM_MODEM_STATE_DISABLING && state != MM_MODEM_STATE_DISABLED,
                   callback, user_data);
}

/*****************************************************************************/
/* Store profile (3GPP profile manager interface): never write +CGDCONT */

static gboolean
profile_manager_store_profile_finish (MMIfaceModem3gppProfileManager  *self,
                                      GAsyncResult                    *res,
                                      gint                            *out_profile_id,
                                      MMBearerApnType                 *out_apn_type,
                                      GError                         **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
profile_manager_store_profile (MMIfaceModem3gppProfileManager *self,
                               MM3gppProfile                  *requested,
                               const gchar                    *index_field,
                               GAsyncReadyCallback             callback,
                               gpointer                        user_data)
{
    g_task_report_new_error (self, callback, user_data, profile_manager_store_profile,
                             MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                             "this modem keeps PDP contexts in non-volatile memory: "
                             "profiles are not written, the APN is given at connection time");
}

/*****************************************************************************/
/* Current SMS storages (Messaging interface)
 *
 * The modem starts with "SM_P" as storage, which ModemManager does not know,
 * so it would pick MT (modem and SIM). Keep received and stored messages in
 * the modem memory (ME) instead: the enabling sequence then sets
 * AT+CPMS=...,"ME","ME" and nothing is written to the SIM. */

static gboolean
messaging_init_current_storages_finish (MMIfaceModemMessaging  *self,
                                        GAsyncResult           *res,
                                        MMSmsStorage           *current_storage,
                                        GError                **error)
{
    g_autoptr(GError) inner = NULL;

    if (!iface_modem_messaging_parent->init_current_storages_finish (self, res, NULL, &inner))
        mm_obj_dbg (self, "current SMS storages not read: %s", inner->message);
    if (current_storage)
        *current_storage = MM_SMS_STORAGE_ME;
    return TRUE;
}

/*****************************************************************************/
/* Acknowledgement of directly routed messages (Messaging interface)
 *
 * The modem runs SMS service phase 2+ (AT+CSMS=1) and ModemManager sets
 * AT+CNMI=2,1,2,1,0: status reports come directly as +CDS. In phase 2+ the
 * host has to acknowledge every directly routed +CDS and +CMT; the modem
 * holds the network's request for that and answers with an error when no
 * acknowledgement comes in time. ModemManager 1.24 never acknowledges, so
 * the network delivered the same status report again and again (40 s to
 * 5 min apart, still after 30 min), each time a new message in the
 * applications.
 *
 * The handlers below replace the generic +CDS one (same pattern, so the
 * port keeps a single handler) and add one for +CMT: they hand the message
 * to ModemManager as the generic handler does, and acknowledge it only once
 * ModemManager has taken it. A message ModemManager cannot take (no message
 * list yet) stays unacknowledged, so the network repeats it later. A PDU
 * that cannot be parsed is acknowledged anyway: a repetition would fail the
 * same way.
 *
 * The commands follow what the vendor software of the device sends: a
 * status report is acknowledged with AT+ECDSCNMA=1,2,"0000", any other
 * message with AT+CNMA=1,2,"0000" (positive acknowledgement with an empty
 * deliver report). Plain AT+CNMA is the fallback when the modem refuses
 * either form.
 *
 * Dual SIM: the message comes on the URC channel of the SIM. The
 * acknowledgement goes there first (the channel is idle, the network waits
 * only some seconds); when the modem refuses it or does not answer, the same
 * command goes on the command channel of the SIM, then plain AT+CNMA there.
 * Which channel the modem expects is not known yet.
 */

#define CMT_REGEX "\\r\\n\\+CMT:\\s*(?:\"[^\"\\r\\n]*\"|[^,\\r\\n]*)\\s*,\\s*(\\d+)\\r\\n([0-9A-Fa-f]+)\\r\\n"
#define SMS_ACK_TIMEOUT 5 /* seconds; the network side waits only some seconds more */

typedef struct {
    MMPortSerialAt *port;
    gboolean        status_report;
    guint           attempt;
    /* dual SIM: the full form once more, on the command channel */
    gboolean        full_form_again;
} SmsAckContext;

static void sms_ack_send (MMBroadbandModemMtkEccci *self, SmsAckContext *ctx);

static void
sms_ack_context_free (SmsAckContext *ctx)
{
    g_clear_object (&ctx->port);
    g_free (ctx);
}

static void
sms_ack_ready (MMBaseModem   *modem,
               GAsyncResult  *res,
               SmsAckContext *ctx)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (modem);
    g_autoptr(GError)         error = NULL;

    if (mm_base_modem_at_command_full_finish (modem, res, &error)) {
        if (self->priv->sim)
            mm_obj_msg (self, "%s acknowledged to the network on %s", ctx->status_report ? "status report" : "message",
                         mm_port_get_device (MM_PORT (ctx->port)));
        else
            mm_obj_dbg (self, "%s acknowledged to the network",
                        ctx->status_report ? "status report" : "message");
        sms_ack_context_free (ctx);
        return;
    }
    if (ctx->attempt == 0 && self->priv->sim && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        MMPortSerialAt *primary = mm_base_modem_peek_port_primary (modem);

        if (primary && primary != ctx->port) {
            mm_obj_msg (self, "acknowledgement on the URC channel failed (%s), trying the command channel",
                         error->message);
            g_set_object (&ctx->port, primary);
            ctx->attempt++;
            ctx->full_form_again = TRUE;
            sms_ack_send (self, ctx);
            return;
        }
    }
    if ((ctx->attempt == 0 || ctx->full_form_again) &&
        (error->domain == MM_MOBILE_EQUIPMENT_ERROR || error->domain == MM_MESSAGE_ERROR)) {
        mm_obj_info (self, "acknowledgement refused (%s), trying plain AT+CNMA", error->message);
        ctx->attempt++;
        ctx->full_form_again = FALSE;
        sms_ack_send (self, ctx);
        return;
    }
    mm_obj_warn (self, "couldn't acknowledge the %s: %s (the network will repeat it)",
                 ctx->status_report ? "status report" : "message", error->message);
    sms_ack_context_free (ctx);
}

static void
sms_ack_send (MMBroadbandModemMtkEccci *self,
              SmsAckContext            *ctx)
{
    const gchar *cmd;

    if (ctx->attempt > 0 && !ctx->full_form_again)
        cmd = "+CNMA";
    else if (ctx->status_report)
        cmd = "+ECDSCNMA=1,2,\"0000\"";
    else
        cmd = "+CNMA=1,2,\"0000\"";
    mm_base_modem_at_command_full (MM_BASE_MODEM (self),
                                   MM_IFACE_PORT_AT (ctx->port),
                                   cmd,
                                   SMS_ACK_TIMEOUT,
                                   FALSE, /* allow_cached */
                                   FALSE, /* is_raw */
                                   NULL,
                                   (GAsyncReadyCallback) sms_ack_ready,
                                   ctx);
}

static void
sms_ack (MMBroadbandModemMtkEccci *self,
         MMPortSerialAt           *port,
         gboolean                  status_report)
{
    SmsAckContext *ctx;

    /* a service code occupies the URC channel for longer than the network waits */
    if (port == self->priv->ussd_port && mm_base_modem_peek_port_primary (MM_BASE_MODEM (self)))
        port = mm_base_modem_peek_port_primary (MM_BASE_MODEM (self));
    ctx = g_new0 (SmsAckContext, 1);
    ctx->port = g_object_ref (port);
    ctx->status_report = status_report;
    sms_ack_send (self, ctx);
}

/* Parse and hand over one directly routed PDU; TRUE when it may be acknowledged */
static gboolean
sms_take_direct (MMBroadbandModemMtkEccci *self,
                 GMatchInfo               *info,
                 const gchar              *what)
{
    g_autoptr(GError)  error = NULL;
    g_autofree gchar  *pdu = NULL;
    MMSmsPart         *part;
    guint              length = 0;

    pdu = g_match_info_fetch (info, 2);
    if (!mm_get_uint_from_match_info (info, 1, &length) || !pdu || !pdu[0]) {
        mm_obj_warn (self, "%s without PDU: acknowledged without content", what);
        return TRUE;
    }
    part = mm_sms_part_3gpp_new_from_pdu (SMS_PART_INVALID_INDEX, pdu, self, &error);
    if (!part) {
        mm_obj_warn (self, "couldn't parse the %s PDU (%s): acknowledged anyway", what, error->message);
        return TRUE;
    }
    if (!mm_iface_modem_messaging_take_part (MM_IFACE_MODEM_MESSAGING (self),
                                             part,
                                             MM_SMS_STATE_RECEIVED,
                                             MM_SMS_STORAGE_UNKNOWN)) {
        mm_obj_warn (self, "%s not taken over: not acknowledged, the network will repeat it", what);
        return FALSE;
    }
    /* dual SIM: one line per message and SIM (content and number are not logged) */
    if (self->priv->sim)
        mm_obj_msg (self, "SIM %u: %s taken over", self->priv->sim, what);
    else
        mm_obj_dbg (self, "%s taken over", what);
    return TRUE;
}

static void
cds_received (MMPortSerialAt           *port,
              GMatchInfo               *info,
              MMBroadbandModemMtkEccci *self)
{
    mm_obj_dbg (self, "got new status report (+CDS)");
    if (sms_take_direct (self, info, "status report"))
        sms_ack (self, port, TRUE);
}

static void
cmt_received (MMPortSerialAt           *port,
              GMatchInfo               *info,
              MMBroadbandModemMtkEccci *self)
{
    mm_obj_dbg (self, "got new directly routed message (+CMT)");
    if (sms_take_direct (self, info, "message"))
        sms_ack (self, port, FALSE);
}

static void
set_sms_ack_handlers (MMBroadbandModemMtkEccci *self,
                      gboolean                  enable)
{
    g_autoptr(GRegex) cds_regex = NULL;
    MMPortSerialAt   *ports[2];
    guint             i;

    cds_regex = mm_3gpp_cds_regex_get ();
    ports[0] = mm_base_modem_peek_port_primary (MM_BASE_MODEM (self));
    ports[1] = mm_base_modem_peek_port_secondary (MM_BASE_MODEM (self));
    for (i = 0; i < G_N_ELEMENTS (ports); i++) {
        if (!ports[i])
            continue;
        /* the generic +CDS handler has the same pattern: replaced in place;
         * on cleanup the generic code has removed it already */
        if (enable)
            mm_port_serial_at_add_unsolicited_msg_handler (ports[i], cds_regex,
                                                           (MMPortSerialAtUnsolicitedMsgFn) cds_received,
                                                           self, NULL);
        mm_port_serial_at_add_unsolicited_msg_handler (ports[i], self->priv->cmt_regex,
                                                       enable ? (MMPortSerialAtUnsolicitedMsgFn) cmt_received : NULL,
                                                       enable ? self : NULL, NULL);
    }
}

static gboolean
messaging_setup_unsolicited_events_finish (MMIfaceModemMessaging  *self,
                                           GAsyncResult           *res,
                                           GError                **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
parent_messaging_setup_unsolicited_events_ready (MMIfaceModemMessaging *self,
                                                 GAsyncResult          *res,
                                                 GTask                 *task)
{
    GError *error = NULL;

    if (!iface_modem_messaging_parent->setup_unsolicited_events_finish (self, res, &error))
        g_task_return_error (task, error);
    else {
        set_sms_ack_handlers (MM_BROADBAND_MODEM_MTK_ECCCI (self), TRUE);
        g_task_return_boolean (task, TRUE);
    }
    g_object_unref (task);
}

static void
messaging_setup_unsolicited_events (MMIfaceModemMessaging *self,
                                    GAsyncReadyCallback    callback,
                                    gpointer               user_data)
{
    iface_modem_messaging_parent->setup_unsolicited_events (
        self,
        (GAsyncReadyCallback) parent_messaging_setup_unsolicited_events_ready,
        g_task_new (self, NULL, callback, user_data));
}

static gboolean
messaging_cleanup_unsolicited_events_finish (MMIfaceModemMessaging  *self,
                                             GAsyncResult           *res,
                                             GError                **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
parent_messaging_cleanup_unsolicited_events_ready (MMIfaceModemMessaging *self,
                                                   GAsyncResult          *res,
                                                   GTask                 *task)
{
    GError *error = NULL;

    set_sms_ack_handlers (MM_BROADBAND_MODEM_MTK_ECCCI (self), FALSE);
    if (!iface_modem_messaging_parent->cleanup_unsolicited_events_finish (self, res, &error))
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
messaging_cleanup_unsolicited_events (MMIfaceModemMessaging *self,
                                      GAsyncReadyCallback    callback,
                                      gpointer               user_data)
{
    iface_modem_messaging_parent->cleanup_unsolicited_events (
        self,
        (GAsyncReadyCallback) parent_messaging_cleanup_unsolicited_events_ready,
        g_task_new (self, NULL, callback, user_data));
}

/*
 * SMS service phase 2+ before the indications are switched on: the modem
 * may have been left in phase 2 (AT+CSMS=0). The modem then acknowledges by
 * itself, and a report ModemManager misses is lost.
 */
static gboolean
messaging_enable_unsolicited_events_finish (MMIfaceModemMessaging  *self,
                                            GAsyncResult           *res,
                                            GError                **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
cnmi_dual_ready (MMBaseModem  *self,
                 GAsyncResult *res,
                 GTask        *task)
{
    g_autoptr(GError) error = NULL;

    if (!mm_base_modem_at_command_finish (self, res, &error))
        mm_obj_warn (self, "couldn't route messages directly (AT%s): %s, they go to the storage",
                     CNMI_DUAL_SIM, error->message);
    else
        mm_obj_dbg (self, "messages routed directly to the host");
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

/*
 * Dual SIM: the generic indication settings (AT+CNMI=2,1,2,1,0) store a new
 * message in the current storage ("ME") and announce it (+CMTI). Whether the
 * modem keeps one such storage per SIM is not known; with a shared one each
 * modem object would list (and the applications delete) the messages of the
 * other SIM. So the messages of both SIMs are routed directly
 * (AT+CNMI=1,2,2,1,1 on the channel of each SIM), which comes as +CMT on the
 * URC channel of the SIM, and acknowledged (see "Acknowledgement of directly
 * routed messages").
 */
static void
parent_messaging_enable_unsolicited_events_ready (MMIfaceModemMessaging *self,
                                                  GAsyncResult          *res,
                                                  GTask                 *task)
{
    GError *error = NULL;

    if (!iface_modem_messaging_parent->enable_unsolicited_events_finish (self, res, &error)) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    if (MM_BROADBAND_MODEM_MTK_ECCCI (self)->priv->sim) {
        mm_base_modem_at_command (MM_BASE_MODEM (self), CNMI_DUAL_SIM, 5, FALSE,
                                  (GAsyncReadyCallback) cnmi_dual_ready, task);
        return;
    }
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
csms_ready (MMBaseModem  *self,
            GAsyncResult *res,
            GTask        *task)
{
    g_autoptr(GError)  error = NULL;
    const gchar       *response;

    response = mm_base_modem_at_command_finish (self, res, &error);
    if (!response)
        mm_obj_warn (self, "couldn't select SMS service phase 2+ (AT+CSMS=1): %s", error->message);
    else
        mm_obj_dbg (self, "SMS service phase 2+: %s", response);
    iface_modem_messaging_parent->enable_unsolicited_events (
        MM_IFACE_MODEM_MESSAGING (self),
        (GAsyncReadyCallback) parent_messaging_enable_unsolicited_events_ready,
        task);
}

static void
messaging_enable_unsolicited_events (MMIfaceModemMessaging *self,
                                     GAsyncReadyCallback    callback,
                                     gpointer               user_data)
{
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+CSMS=1", 5, FALSE,
                              (GAsyncReadyCallback) csms_ready,
                              g_task_new (self, NULL, callback, user_data));
}

/*****************************************************************************/
/* Voice: call list (+CLCC) with the in-band ringing of "Call progress"
 *
 * The reply comes on another channel than the progress reports (+ECPI). When
 * a call changed between the command and its reply, the list may be older
 * than the report: a new call missing in it would be taken as ended, a call
 * that just ended would come back. Such a list is thrown away and read anew.
 * When the calls keep changing the reading fails: ModemManager has the state
 * of the calls from the reports then. */

#define CALL_LIST_ATTEMPTS 3

typedef struct {
    guint changes;  /* call_changes when the list was asked for */
    guint attempts;
} CallListContext;

static void call_list_read (GTask *task);

static gboolean
voice_load_call_list_finish (MMIfaceModemVoice  *self,
                             GAsyncResult       *res,
                             GList             **call_info_list,
                             GError            **error)
{
    GList  *list;
    GError *inner_error = NULL;

    list = g_task_propagate_pointer (G_TASK (res), &inner_error);
    if (inner_error) {
        g_propagate_error (error, inner_error);
        return FALSE;
    }
    /* the modem does not know this one yet, and a list without it would end it */
    if (mm_ims_calls_mtk_eccci_redials (MM_BROADBAND_MODEM_MTK_ECCCI (self))) {
        mm_3gpp_call_info_list_free (list);
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_RETRY, "a call is dialed once more");
        return FALSE;
    }
    /* now, not when the reply came: this is compared with the calls at once */
    *call_info_list = mm_ims_calls_mtk_eccci_complete_list (MM_BROADBAND_MODEM_MTK_ECCCI (self), list);
    return TRUE;
}

/* A call that is active or held but unknown was set up before ModemManager
 * started (a restart during the call). The generic call list handling only
 * takes new incoming calls (ringing or waiting); these get a call object too,
 * so that they can be hung up and their audio is followed. An outgoing call
 * that is not answered yet only from the first list: in a later one it can be
 * a call that was just hung up. */
typedef struct {
    MMCallDirection  direction;
    MMBaseCall      *call;
} NoIndexContext;

static void
call_find_no_index (MMBaseCall     *call,
                    NoIndexContext *ctx)
{
    if (!mm_base_call_get_index (call) && mm_base_call_get_direction (call) == ctx->direction &&
        mm_base_call_get_state (call) != MM_CALL_STATE_TERMINATED && mm_base_call_get_state (call) != MM_CALL_STATE_UNKNOWN)
        ctx->call = call;
}

static void
voice_adopt_running_calls (MMBroadbandModemMtkEccci *self,
                           GList                    *call_info_list)
{
    g_autoptr(MMCallList)  calls = NULL;
    GList                 *l;

    g_object_get (self, MM_IFACE_MODEM_VOICE_CALL_LIST, &calls, NULL);
    if (!calls)
        return;
    for (l = call_info_list; l; l = g_list_next (l)) {
        MMCallInfo     *info = l->data;
        NoIndexContext  no_index = { info->direction, NULL };
        MMBaseCall     *call;

        if ((info->state != MM_CALL_STATE_ACTIVE && info->state != MM_CALL_STATE_HELD &&
             (self->priv->call_list_known || info->direction != MM_CALL_DIRECTION_OUTGOING ||
              (info->state != MM_CALL_STATE_DIALING && info->state != MM_CALL_STATE_RINGING_OUT))) ||
            info->direction == MM_CALL_DIRECTION_UNKNOWN ||
            mm_ims_calls_mtk_eccci_is_over (self, info->index) ||
            mm_call_list_get_call_by_index (calls, info->index))
            continue;
        /* answered before its id was known (no +ECPI): not a new one */
        mm_call_list_foreach (calls, (MMCallListForeachFunc) call_find_no_index, &no_index);
        if (no_index.call) {
            mm_base_call_set_index (no_index.call, info->index);
            continue;
        }
        mm_obj_msg (self, "call %u was set up before: %s, %s", info->index,
                    mm_call_direction_get_string (info->direction),
                    mm_call_state_get_string (info->state));
        call = voice_create_call (MM_IFACE_MODEM_VOICE (self), info->direction, info->number);
        mm_base_call_set_index (call, info->index);
        mm_base_call_change_state (call, info->state, MM_CALL_STATE_REASON_UNKNOWN);
        mm_base_call_export (call);
        mm_call_list_add_call (calls, call);
        g_object_unref (call);
    }
}

static void
parent_voice_load_call_list_ready (MMIfaceModemVoice *_self,
                                   GAsyncResult      *res,
                                   GTask             *task)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (_self);
    CallListContext          *ctx = g_task_get_task_data (task);
    GError                   *error = NULL;
    GList                    *list = NULL;
    GList                    *l;

    if (!iface_modem_voice_parent->load_call_list_finish (_self, res, &list, &error)) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    if (ctx->changes != self->priv->call_changes) {
        mm_3gpp_call_info_list_free (list);
        if (ctx->attempts < CALL_LIST_ATTEMPTS) {
            mm_obj_dbg (self, "a call changed while the call list was read: reading it again");
            call_list_read (task);
            return;
        }
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_RETRY,
                                 "the calls changed while the call list was read");
        g_object_unref (task);
        return;
    }
    for (l = list; l; l = g_list_next (l)) {
        MMCallInfo *info = l->data;

        if (info->state == MM_CALL_STATE_DIALING && info->index < 32 &&
            (self->priv->inband_calls & (1u << info->index)))
            info->state = MM_CALL_STATE_RINGING_OUT;
    }
    /* MM updates Voice.Calls on additions and deletions. Also publish the
     * first confirmed empty list after restart: the initial bus value is
     * indistinguishable from an unqueried modem. Never overwrite a list
     * already published by an intervening call event. */
    if (!list) {
        MmGdbusModemVoice *voice = NULL;
        const gchar *empty[] = { NULL };

        g_object_get (self, MM_IFACE_MODEM_VOICE_DBUS_SKELETON, &voice, NULL);
        if (voice && !mm_gdbus_modem_voice_get_calls (voice))
            mm_gdbus_modem_voice_set_calls (voice, empty);
        g_clear_object (&voice);
    }
    voice_adopt_running_calls (self, list);
    self->priv->call_list_known = TRUE;
    g_task_return_pointer (task, list, (GDestroyNotify) mm_3gpp_call_info_list_free);
    g_object_unref (task);
}

static void
known_call_cb (MMBaseCall  *call,
               GList      **list)
{
    MMCallState  state = mm_base_call_get_state (call);
    MMCallInfo  *info;

    if (state == MM_CALL_STATE_TERMINATED || state == MM_CALL_STATE_UNKNOWN)
        return;
    info = g_slice_new0 (MMCallInfo);
    info->index = mm_base_call_get_index (call);
    info->direction = mm_base_call_get_direction (call);
    info->state = state;
    info->number = g_strdup (mm_base_call_get_number (call));
    *list = g_list_prepend (*list, info);
}

/* +CLCC is an error during a call over IMS that the modem has a part in, and there is no other call beside it. What is
 * known of the calls stays as it is. */
static void
call_list_as_known (GTask *task)
{
    MMBroadbandModemMtkEccci *self = g_task_get_source_object (task);
    g_autoptr(MMCallList)     calls = NULL;
    GList                    *list = NULL;
    GList                    *l;

    g_object_get (self, MM_IFACE_MODEM_VOICE_CALL_LIST, &calls, NULL);
    if (calls)
        mm_call_list_foreach (calls, (MMCallListForeachFunc) known_call_cb, &list);
    for (l = list; l && ((MMCallInfo *) l->data)->index; l = g_list_next (l));
    if (l) {
        mm_3gpp_call_info_list_free (list);
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_RETRY,
                                 "the modem has not told the id of a call yet");
    } else
        g_task_return_pointer (task, list, (GDestroyNotify) mm_3gpp_call_info_list_free);
    g_object_unref (task);
}

static void
call_list_read (GTask *task)
{
    MMBroadbandModemMtkEccci *self = g_task_get_source_object (task);
    CallListContext          *ctx = g_task_get_task_data (task);

    ctx->changes = self->priv->call_changes;
    ctx->attempts++;
    iface_modem_voice_parent->load_call_list (MM_IFACE_MODEM_VOICE (self),
                                              (GAsyncReadyCallback) parent_voice_load_call_list_ready,
                                              task);
}

static void
voice_load_call_list (MMIfaceModemVoice   *self,
                      GAsyncReadyCallback  callback,
                      gpointer             user_data)
{
    GTask *task;

    task = g_task_new (self, NULL, callback, user_data);
    if (mm_ims_calls_mtk_eccci_has_leg (MM_BROADBAND_MODEM_MTK_ECCCI (self))) {
        call_list_as_known (task);
        return;
    }
    g_task_set_task_data (task, g_new0 (CallListContext, 1), g_free);
    call_list_read (task);
}

/*****************************************************************************/
/* Voice: messages without the call id
 *
 * +CCWA, RING, +CRING, +CLIP and NO CARRIER/BUSY do not say which call they
 * mean. ModemManager takes them for the newest call or the one with the same
 * number; with two calls, or when one is read late, that is the wrong one.
 * Every one of these messages goes with progress reports (+ECPI), which have
 * the id. Here the messages change no call by themselves, they only have the
 * calls compared with the modem (+CLCC) a moment later, in case the progress
 * reports did not come. */

#define CALL_SYNC_DELAY 500 /* ms; the progress report of the end comes up to 0.3 s after NO CARRIER */

static void
call_sync_ready (MMIfaceModemVoice *self,
                 GAsyncResult      *res)
{
    g_autoptr(GError) error = NULL;

    if (!mm_iface_modem_voice_reload_all_calls_finish (self, res, &error) &&
        g_error_matches (error, MM_CORE_ERROR, MM_CORE_ERROR_RETRY))
        call_sync_schedule (MM_BROADBAND_MODEM_MTK_ECCCI (self));
}

static gboolean
call_sync_cb (MMBroadbandModemMtkEccci *self)
{
    self->priv->call_sync_id = 0;
    mm_iface_modem_voice_reload_all_calls (MM_IFACE_MODEM_VOICE (self), (GAsyncReadyCallback) call_sync_ready, NULL);
    return G_SOURCE_REMOVE;
}

static void
call_sync_schedule (MMBroadbandModemMtkEccci *self)
{
    if (!self->priv->call_sync_id)
        self->priv->call_sync_id = g_timeout_add (CALL_SYNC_DELAY, (GSourceFunc) call_sync_cb, self);
}

void
mm_broadband_modem_mtk_eccci_calls_changed (MMBroadbandModemMtkEccci *self,
                                            gboolean                  compare)
{
    self->priv->call_changes++;
    if (compare)
        call_sync_schedule (self);
}

typedef struct {
    MMBroadbandModemMtkEccci *self;
    MMBaseCall               *call;
} FindDialingContext;

static void
call_message_received (MMPortSerialAt           *port,
                       GMatchInfo               *match_info,
                       MMBroadbandModemMtkEccci *self)
{
    mm_obj_dbg (self, "message about a call without its id: comparing the calls");
    call_sync_schedule (self);
}

static void
call_find_dialing (MMBaseCall         *call,
                   FindDialingContext *ctx)
{
    if (mm_base_call_get_state (call) == MM_CALL_STATE_DIALING && !mm_ims_calls_mtk_eccci_follows_service (ctx->self, call))
        ctx->call = call;
}

static void
call_end_received (MMPortSerialAt           *port,
                   GMatchInfo               *match_info,
                   MMBroadbandModemMtkEccci *self)
{
    g_autoptr(MMCallList)  list = NULL;
    g_autofree gchar      *code = NULL;
    FindDialingContext     dialing = { self, NULL };

    code = g_match_info_fetch (match_info, 1);
    /* on the command channel it is the result of ATD: that call failed, and ModemManager has to stop waiting for the
     * reply before anything else can be asked there */
    if (port == mm_base_modem_peek_port_primary (MM_BASE_MODEM (self))) {
        g_object_get (self, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
        if (list)
            mm_call_list_foreach (list, (MMCallListForeachFunc) call_find_dialing, &dialing);
        if (dialing.call) {
            mm_obj_info (self, "dialing failed: %s", code);
            mm_base_call_change_state (dialing.call, MM_CALL_STATE_TERMINATED,
                                       g_str_equal (code, "BUSY") ? MM_CALL_STATE_REASON_REFUSED_OR_BUSY :
                                                                    MM_CALL_STATE_REASON_UNKNOWN);
        }
    }
    mm_obj_dbg (self, "a call ended (%s): comparing the calls", code);
    call_sync_schedule (self);
}

static gboolean
voice_task_finish (MMIfaceModemVoice  *self,
                     GAsyncResult       *res,
                     GError            **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
parent_voice_setup_unsolicited_events_ready (MMIfaceModemVoice *_self,
                                             GAsyncResult      *res,
                                             GTask             *task)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (_self);
    g_autoptr(GRegex)         ring = mm_voice_ring_regex_get ();
    g_autoptr(GRegex)         cring = mm_voice_cring_regex_get ();
    g_autoptr(GRegex)         clip = mm_voice_clip_regex_get ();
    g_autoptr(GRegex)         ccwa = mm_voice_ccwa_regex_get ();
    MMPortSerialAt           *urc_port;
    GError                   *error = NULL;

    if (!iface_modem_voice_parent->setup_unsolicited_events_finish (_self, res, &error)) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    /* the same expressions: these take the place of the handlers set by ModemManager */
    add_urc_handler (self, ring, (MMPortSerialAtUnsolicitedMsgFn) call_message_received);
    add_urc_handler (self, cring, (MMPortSerialAtUnsolicitedMsgFn) call_message_received);
    add_urc_handler (self, clip, (MMPortSerialAtUnsolicitedMsgFn) call_message_received);
    add_urc_handler (self, ccwa, (MMPortSerialAtUnsolicitedMsgFn) call_message_received);
    /* The expression of ModemManager for +CCWA reads on into the next line when nothing follows the class: the
     * progress report with the id of the new call, which comes in one piece with +CCWA, was lost. The handler added
     * last is tried first. */
    add_urc_handler (self, self->priv->ccwa_regex, (MMPortSerialAtUnsolicitedMsgFn) call_message_received);
    /* ModemManager listens for the end only during a call. A service code runs on the URC channel for seconds, and the
     * end of a call that only rang, or one with a progress report behind it, was taken for the result of the code. */
    urc_port = mm_base_modem_peek_port_secondary (MM_BASE_MODEM (self));
    if (urc_port)
        mm_port_serial_at_add_unsolicited_msg_handler (urc_port, self->priv->call_end_urc_regex,
                                                       (MMPortSerialAtUnsolicitedMsgFn) call_end_received, self, NULL);
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
voice_setup_unsolicited_events (MMIfaceModemVoice   *self,
                                GAsyncReadyCallback  callback,
                                gpointer             user_data)
{
    iface_modem_voice_parent->setup_unsolicited_events (
        self,
        (GAsyncReadyCallback) parent_voice_setup_unsolicited_events_ready,
        g_task_new (self, NULL, callback, user_data));
}

static void
voice_cleanup_unsolicited_events (MMIfaceModemVoice   *_self,
                                  GAsyncReadyCallback  callback,
                                  gpointer             user_data)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (_self);
    MMPortSerialAt           *urc_port = mm_base_modem_peek_port_secondary (MM_BASE_MODEM (self));

    add_urc_handler (self, self->priv->ccwa_regex, NULL);
    if (urc_port)
        mm_port_serial_at_add_unsolicited_msg_handler (urc_port, self->priv->call_end_urc_regex, NULL, NULL, NULL);
    if (self->priv->call_sync_id) {
        g_source_remove (self->priv->call_sync_id);
        self->priv->call_sync_id = 0;
    }
    iface_modem_voice_parent->cleanup_unsolicited_events (_self, callback, user_data);
}

static void
parent_voice_setup_in_call_unsolicited_events_ready (MMIfaceModemVoice *_self,
                                                     GAsyncResult      *res,
                                                     GTask             *task)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (_self);
    GError                   *error = NULL;

    if (!iface_modem_voice_parent->setup_in_call_unsolicited_events_finish (_self, res, &error)) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    add_urc_handler (self, self->priv->call_end_regex, (MMPortSerialAtUnsolicitedMsgFn) call_end_received);
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
voice_setup_in_call_unsolicited_events (MMIfaceModemVoice   *self,
                                        GAsyncReadyCallback  callback,
                                        gpointer             user_data)
{
    iface_modem_voice_parent->setup_in_call_unsolicited_events (
        self,
        (GAsyncReadyCallback) parent_voice_setup_in_call_unsolicited_events_ready,
        g_task_new (self, NULL, callback, user_data));
}

/*****************************************************************************/
/* Voice: commands for two calls (AT+CHLD=2, AT+CHLD=1)
 *
 * They name no call: AT+CHLD=2 holds the active call and accepts the waiting
 * or held one, AT+CHLD=1 ends the active one instead. When the caller of the
 * waiting call has hung up just before, AT+CHLD=1 only ends the running call.
 * So the calls are compared with the modem first (+CLCC), and the command
 * goes out only when the second call still exists. When the first call is
 * gone meanwhile, the second one is an ordinary ringing call and gets ATA.
 * What is left is the time between the reply to +CLCC and the command.
 *
 * Only one of these at a time: a second tap would swap the calls again. The
 * long timeout is that of hanging up: a late reply must not be taken for the
 * reply to the next command. Afterwards the calls are compared once more. */

typedef struct {
    guint active;
    guint held;
    guint waiting;
    guint ringing;
} CallCounts;

typedef struct {
    gboolean hangup;    /* AT+CHLD=1, else AT+CHLD=2 */
    gboolean second;    /* a second call was known at the request */
} CallCommand;

static void
call_counts_cb (MMBaseCall *call,
                CallCounts *n)
{
    switch (mm_base_call_get_state (call)) {
    case MM_CALL_STATE_ACTIVE:
        n->active++;
        break;
    case MM_CALL_STATE_HELD:
        n->held++;
        break;
    case MM_CALL_STATE_WAITING:
        n->waiting++;
        break;
    case MM_CALL_STATE_RINGING_IN:
        n->ringing++;
        break;
    case MM_CALL_STATE_UNKNOWN:
    case MM_CALL_STATE_DIALING:
    case MM_CALL_STATE_RINGING_OUT:
    case MM_CALL_STATE_TERMINATED:
    default:
        break;
    }
}

static void
call_counts (MMBroadbandModemMtkEccci *self,
             CallCounts               *n)
{
    g_autoptr(MMCallList) list = NULL;

    memset (n, 0, sizeof (*n));
    g_object_get (self, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
    if (list)
        mm_call_list_foreach (list, (MMCallListForeachFunc) call_counts_cb, n);
}

static void
call_command_done (GTask  *task,
                   GError *error)
{
    MMBroadbandModemMtkEccci *self = g_task_get_source_object (task);

    self->priv->call_command_busy = FALSE;
    call_sync_schedule (self);
    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
call_command_ready (MMBaseModem  *self,
                    GAsyncResult *res,
                    GTask        *task)
{
    GError *error = NULL;

    mm_base_modem_at_command_finish (self, res, &error);
    call_command_done (task, error);
}

static void
call_command_checked (MMIfaceModemVoice *_self,
                      GAsyncResult      *res,
                      GTask             *task)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (_self);
    CallCommand              *ctx = g_task_get_task_data (task);
    CallCounts                n;
    GError                   *error = NULL;
    const gchar              *cmd;

    if (!mm_iface_modem_voice_reload_all_calls_finish (_self, res, &error)) {
        call_command_done (task, error);
        return;
    }
    call_counts (self, &n);
    if (n.ringing && !n.active)
        cmd = "ATA";
    else if (ctx->second && !n.waiting && !n.held && !n.ringing) {
        call_command_done (task, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                                      "the other call has ended"));
        return;
    } else if (!ctx->hangup && n.active && n.held && n.waiting) {
        call_command_done (task, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                                      "there is a held call already"));
        return;
    } else
        cmd = ctx->hangup ? "+CHLD=1" : "+CHLD=2";
    mm_base_modem_at_command (MM_BASE_MODEM (self), cmd, HANGUP_TIMEOUT, FALSE,
                              (GAsyncReadyCallback) call_command_ready, task);
}

static void
call_command_ims_ready (GObject      *source,
                        GAsyncResult *res,
                        GTask        *task)
{
    GError *error = NULL;

    g_task_propagate_boolean (G_TASK (res), &error);
    call_command_done (task, error);
}

static void
call_command (MMIfaceModemVoice   *_self,
              gboolean             hangup,
              GAsyncReadyCallback  callback,
              gpointer             user_data)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (_self);
    CallCommand              *ctx;
    CallCounts                n;
    GTask                    *task;

    task = g_task_new (self, NULL, callback, user_data);
    if (self->priv->call_command_busy) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_IN_PROGRESS,
                                 "another command for the calls is under way");
        g_object_unref (task);
        return;
    }
    self->priv->call_command_busy = TRUE;
    /* the modem would do it without the call it does not know */
    if (mm_ims_calls_mtk_eccci_switch (self, hangup, (GAsyncReadyCallback) call_command_ims_ready, task))
        return;
    call_counts (self, &n);
    ctx = g_new0 (CallCommand, 1);
    ctx->hangup = hangup;
    ctx->second = n.waiting || n.held || n.ringing;
    g_task_set_task_data (task, ctx, g_free);
    mm_iface_modem_voice_reload_all_calls (_self, (GAsyncReadyCallback) call_command_checked, task);
}

static void
voice_hold_and_accept (MMIfaceModemVoice   *self,
                       GAsyncReadyCallback  callback,
                       gpointer             user_data)
{
    call_command (self, FALSE, callback, user_data);
}

static void
voice_hangup_and_accept (MMIfaceModemVoice   *self,
                         GAsyncReadyCallback  callback,
                         gpointer             user_data)
{
    call_command (self, TRUE, callback, user_data);
}

static void
hangup_all_ready (MMBaseModem  *self,
                  GAsyncResult *res,
                  GTask        *task)
{
    GError *error = NULL;

    if (!mm_base_modem_at_command_finish (self, res, &error)) {
        call_sync_schedule (MM_BROADBAND_MODEM_MTK_ECCCI (self));
        g_task_return_error (task, error);
    } else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
voice_hangup_all (MMIfaceModemVoice   *self,
                  GAsyncReadyCallback  callback,
                  gpointer             user_data)
{
    gboolean over_ims = mm_ims_calls_mtk_eccci_only_ims (MM_BROADBAND_MODEM_MTK_ECCCI (self), NULL);

    /* there are no others then */
    if (mm_ims_calls_mtk_eccci_hangup_leg (MM_BROADBAND_MODEM_MTK_ECCCI (self), callback, user_data))
        return;
    if (over_ims) {
        mm_ims_calls_mtk_eccci_hangup_all (MM_BROADBAND_MODEM_MTK_ECCCI (self));
        if (!call_count (MM_BROADBAND_MODEM_MTK_ECCCI (self))) {
            GTask *task = g_task_new (self, NULL, callback, user_data);

            g_task_return_boolean (task, TRUE);
            g_object_unref (task);
            return;
        }
    }
    /* AT+CHUP for a single call, as before; with several calls it is not known which ones it ends */
    mm_base_modem_at_command (MM_BASE_MODEM (self),
                              call_count (MM_BROADBAND_MODEM_MTK_ECCCI (self)) > 1 ? "+CHLD=6" : "+CHUP",
                              HANGUP_TIMEOUT, FALSE, (GAsyncReadyCallback) hangup_all_ready,
                              g_task_new (self, NULL, callback, user_data));
}

/*****************************************************************************/
/* Voice: support check
 *
 * The generic check probes with ATH, which hangs up a call that is running
 * when ModemManager starts. Voice works on this modem; only +CLCC is checked,
 * for the periodic call list. */

static gboolean
voice_check_support_finish (MMIfaceModemVoice  *self,
                            GAsyncResult       *res,
                            GError            **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
voice_clcc_check_ready (MMBaseModem  *self,
                        GAsyncResult *res,
                        GTask        *task)
{
    gboolean clcc;

    clcc = !!mm_base_modem_at_command_finish (self, res, NULL);
    g_object_set (self, MM_IFACE_MODEM_VOICE_PERIODIC_CALL_LIST_CHECK_DISABLED, !clcc, NULL);
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
voice_check_support (MMIfaceModemVoice   *self,
                     GAsyncReadyCallback  callback,
                     gpointer             user_data)
{
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+CLCC=?", 3, FALSE,
                              (GAsyncReadyCallback) voice_clcc_check_ready,
                              g_task_new (self, NULL, callback, user_data));
}

/*****************************************************************************/
/* Voice: all call progress reports on (+ECPI, see "Call progress") */

static gboolean
voice_enable_unsolicited_events_finish (MMIfaceModemVoice  *self,
                                        GAsyncResult       *res,
                                        GError            **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
ecpi_enable_ready (MMBaseModem  *self,
                   GAsyncResult *res,
                   GTask        *task)
{
    g_autoptr(GError) error = NULL;

    if (!mm_base_modem_at_command_finish (self, res, &error))
        mm_obj_warn (self, "couldn't enable call progress reports: %s", error->message);
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
    /* a call can be running already (ModemManager started anew during a call):
     * read the calls of the modem once, they are only reported on changes */
    mm_iface_modem_voice_reload_all_calls (MM_IFACE_MODEM_VOICE (self), NULL, NULL);
}

static void
parent_voice_enable_unsolicited_events_ready (MMIfaceModemVoice *self,
                                              GAsyncResult      *res,
                                              GTask             *task)
{
    GError *error = NULL;

    if (!iface_modem_voice_parent->enable_unsolicited_events_finish (self, res, &error)) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+ECPI=4294967295", 3, FALSE,
                              (GAsyncReadyCallback) ecpi_enable_ready, task);
}

static void
voice_enable_unsolicited_events (MMIfaceModemVoice   *self,
                                 GAsyncReadyCallback  callback,
                                 gpointer             user_data)
{
    iface_modem_voice_parent->enable_unsolicited_events (
        self,
        (GAsyncReadyCallback) parent_voice_enable_unsolicited_events_ready,
        g_task_new (self, NULL, callback, user_data));
}

/*****************************************************************************/
/* USSD and service codes (Modem3gpp.Ussd)
 *
 * The modem takes the two kinds of codes from the dial pad on different ways, and the generic code of ModemManager
 * reaches neither: it sends the code as hexadecimal digits, which this modem takes literally.
 *
 * Service codes (call waiting, forwarding, barring, numbers): AT+ECUSD=1,1,"<code>". The reply is that of the 3GPP
 * command for the service (+CCWA, +CCFC, +CLCK, +CLIR, ...) on the same channel before OK, measured after 5 to 16 s:
 * the modem goes to 2G for it. Calls have to be approved, answered and hung up in that time, so the command
 * goes to the URC channel and leaves the command channel free. The caller gets a text (see mm-ussd-mtk-eccci.c).
 *
 * Everything else is USSD: AT+ECUSD=2,1,"<string>",15, answered with OK at once and with +CUSD on the URC channel
 * some seconds later. This network closes the session together with the answer: status 2 ("terminated by the
 * network") with a text is an answer. After status 1 the network waits for a reply (Respond), sent in the same way.
 *
 * PIN and PUK codes are refused, they would go to the network in the clear.
 *
 * A request is done exactly once: by the reply, an error, the timer or a cancellation. Whatever comes later finds
 * no request and is a message of the network, or nothing. */

#define USSD_COMMAND_TIMEOUT  30 /* seconds until OK */
#define USSD_SERVICE_TIMEOUT 120 /* seconds until the reply to a service code */
#define USSD_REPLY_TIMEOUT    60 /* seconds from OK to +CUSD */

typedef struct {
    MMMtkServiceCode *service;  /* NULL: USSD */
    gboolean          accepted; /* USSD: the modem said OK */
    gchar            *clip;     /* reply to *#30#, taken out by its handler */
} UssdContext;

static void
ussd_context_free (UssdContext *ctx)
{
    g_clear_pointer (&ctx->service, mm_mtk_service_code_free);
    g_free (ctx->clip);
    g_free (ctx);
}

static void
ussd_set_state (MMBroadbandModemMtkEccci    *self,
                MMModem3gppUssdSessionState  state)
{
    /* unknown while the modem is not enabled */
    if (mm_iface_modem_3gpp_ussd_get_state (MM_IFACE_MODEM_3GPP_USSD (self)) != MM_MODEM_3GPP_USSD_SESSION_STATE_UNKNOWN)
        mm_iface_modem_3gpp_ussd_update_state (MM_IFACE_MODEM_3GPP_USSD (self), state);
}

/* The request is done: with a text, or with an error */
static void
ussd_done (MMBroadbandModemMtkEccci    *self,
           MMModem3gppUssdSessionState  state,
           gchar                       *text,
           GError                      *error)
{
    g_autoptr(GTask) task = g_steal_pointer (&self->priv->ussd_task);

    if (self->priv->ussd_timer) {
        g_source_remove (self->priv->ussd_timer);
        self->priv->ussd_timer = 0;
    }
    ussd_set_state (self, state);
    g_assert (task && !text != !error);
    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_pointer (task, text, g_free);
}

static void
ussd_end_session (MMBroadbandModemMtkEccci *self)
{
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+ECUSD=2,2", 10, FALSE, NULL, NULL);
}

static gboolean
ussd_reply_timeout (MMBroadbandModemMtkEccci *self)
{
    self->priv->ussd_timer = 0;
    ussd_end_session (self);
    ussd_done (self, MM_MODEM_3GPP_USSD_SESSION_STATE_IDLE, NULL,
               g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_TIMEOUT, "No answer from the network"));
    return G_SOURCE_REMOVE;
}

/* An error of the modem, in words for the user where ModemManager has only a number */
static GError *
ussd_error (UssdContext *ctx,
            GError      *error)
{
    const gchar *what = ctx->service ? mm_mtk_service_code_name (ctx->service) : "USSD";
    GError      *result;

    if (g_error_matches (error, MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_INCORRECT_PASSWORD))
        result = g_error_new (error->domain, error->code, "%s: wrong password", what);
    else if (g_error_matches (error, MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_UNKNOWN))
        result = g_error_new (error->domain, error->code, "%s: refused by the network or the modem (%s)",
                              what, error->message);
    else if (g_error_matches (error, MM_SERIAL_ERROR, MM_SERIAL_ERROR_RESPONSE_TIMEOUT))
        result = g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_TIMEOUT, "%s: no answer from the modem", what);
    else
        result = g_error_new (error->domain, error->code, "%s: %s", what, error->message);
    g_error_free (error);
    return result;
}

static void
ussd_service_ready (MMBaseModem  *modem,
                    GAsyncResult *res,
                    GTask        *request)
{
    g_autoptr(GTask)          task = request;
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (modem);
    UssdContext              *ctx = g_task_get_task_data (task);
    GError                   *error = NULL;
    const gchar              *reply;

    reply = mm_base_modem_at_command_full_finish (modem, res, &error);
    g_clear_object (&self->priv->ussd_port);
    if (task != self->priv->ussd_task) {
        mm_obj_dbg (self, "reply to a cancelled service code");
        g_clear_error (&error);
        return;
    }
    if (error)
        ussd_done (self, MM_MODEM_3GPP_USSD_SESSION_STATE_IDLE, NULL, ussd_error (ctx, error));
    else
        ussd_done (self, MM_MODEM_3GPP_USSD_SESSION_STATE_IDLE,
                   mm_mtk_service_code_text (ctx->service, ctx->clip ? ctx->clip : reply), NULL);
}

static void
ussd_command_ready (MMBaseModem  *modem,
                    GAsyncResult *res,
                    GTask        *request)
{
    g_autoptr(GTask)          task = request;
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (modem);
    UssdContext              *ctx = g_task_get_task_data (task);
    GError                   *error = NULL;

    mm_base_modem_at_command_finish (modem, res, &error);
    if (task != self->priv->ussd_task) {
        g_clear_error (&error);
        return;
    }
    if (error) {
        ussd_done (self, MM_MODEM_3GPP_USSD_SESSION_STATE_IDLE, NULL, ussd_error (ctx, error));
        return;
    }
    ctx->accepted = TRUE;
    self->priv->ussd_timer = g_timeout_add_seconds (USSD_REPLY_TIMEOUT, (GSourceFunc) ussd_reply_timeout, self);
}

static void
cusd_received (MMPortSerialAt           *port,
               GMatchInfo               *info,
               MMBroadbandModemMtkEccci *self)
{
    UssdContext                 *ctx = self->priv->ussd_task ? g_task_get_task_data (self->priv->ussd_task) : NULL;
    MMModem3gppUssdSessionState  state = MM_MODEM_3GPP_USSD_SESSION_STATE_IDLE;
    g_autofree gchar            *raw = NULL;
    g_autofree gchar            *text = NULL;
    GError                      *error = NULL;
    guint                        status = 0, dcs = 15;

    mm_get_uint_from_match_info (info, 1, &status);
    mm_get_uint_from_match_info (info, 3, &dcs);
    raw = g_match_info_fetch (info, 2);
    if (raw && raw[0])
        text = g_strchomp (mm_mtk_ussd_decode (raw, dcs));
    /* text and codes can be private: not logged here */
    mm_obj_dbg (self, "message of the network: status %u, %s text, coding %u", status, text ? "with" : "no", dcs);

    if (status == 1)
        state = MM_MODEM_3GPP_USSD_SESSION_STATE_USER_RESPONSE;

    if (!ctx) {
        if (status == 1)
            mm_iface_modem_3gpp_ussd_update_network_request (MM_IFACE_MODEM_3GPP_USSD (self), text ? text : "");
        else if (text)
            mm_iface_modem_3gpp_ussd_update_network_notification (MM_IFACE_MODEM_3GPP_USSD (self), text);
        ussd_set_state (self, state);
        return;
    }
    /* the end of an earlier session, not the answer to this request */
    if (!text && status == 2 && !ctx->accepted) {
        mm_obj_dbg (self, "end of an earlier USSD session");
        return;
    }
    if (text || status <= 1) {
        ussd_done (self, state, text ? g_steal_pointer (&text) : g_strdup (""), NULL);
        return;
    }
    switch (status) {
    case 2:
        error = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_ABORTED, "The network ended the session without an answer");
        break;
    case 4:
        error = g_error_new_literal (MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_NOT_SUPPORTED,
                                     "The network does not support this code");
        break;
    case 5:
        error = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_TIMEOUT, "No answer from the network");
        break;
    default:
        error = g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "The network did not answer the code (status %u)", status);
        break;
    }
    ussd_done (self, MM_MODEM_3GPP_USSD_SESSION_STATE_IDLE, NULL, error);
}

/* Without this handler that of an incoming call takes the line, creates a call and swallows the OK after it */
static void
clip_reply_received (MMPortSerialAt           *port,
                     GMatchInfo               *info,
                     MMBroadbandModemMtkEccci *self)
{
    UssdContext *ctx = self->priv->ussd_task ? g_task_get_task_data (self->priv->ussd_task) : NULL;

    if (ctx && ctx->service) {
        g_free (ctx->clip);
        ctx->clip = g_strstrip (g_match_info_fetch (info, 0));
    }
}

static gchar *
ussd_send_finish (MMIfaceModem3gppUssd  *self,
                  GAsyncResult          *res,
                  GError               **error)
{
    return g_task_propagate_pointer (G_TASK (res), error);
}

static void
ussd_send_service (MMBroadbandModemMtkEccci *self,
                   GTask                    *task)
{
    UssdContext      *ctx = g_task_get_task_data (task);
    g_autofree gchar *command = mm_mtk_service_code_command (ctx->service);
    MMPortSerialAt   *port;

    port = mm_base_modem_get_port_secondary (MM_BASE_MODEM (self));
    if (!port)
        port = mm_base_modem_get_port_primary (MM_BASE_MODEM (self));
    if (!port) {
        ussd_done (self, MM_MODEM_3GPP_USSD_SESSION_STATE_IDLE, NULL,
                   g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "No AT channel"));
        return;
    }
    /* handlers added last are asked first: here, after that for incoming calls */
    mm_port_serial_at_add_unsolicited_msg_handler (port, self->priv->clip_reply_regex,
                                                   (MMPortSerialAtUnsolicitedMsgFn) clip_reply_received, self, NULL);
    self->priv->ussd_port = port;
    mm_base_modem_at_command_full (MM_BASE_MODEM (self), MM_IFACE_PORT_AT (port), command, USSD_SERVICE_TIMEOUT,
                                   FALSE, FALSE, NULL, (GAsyncReadyCallback) ussd_service_ready, g_object_ref (task));
}

static void
ussd_send (MMIfaceModem3gppUssd *iface,
           const gchar          *command,
           GAsyncReadyCallback   callback,
           gpointer              user_data)
{
    MMBroadbandModemMtkEccci    *self = MM_BROADBAND_MODEM_MTK_ECCCI (iface);
    MMModem3gppUssdSessionState  state = mm_iface_modem_3gpp_ussd_get_state (iface);
    g_autoptr(GTask)             task = g_task_new (self, NULL, callback, user_data);
    g_autoptr(MMMtkServiceCode)  service = NULL;
    g_autofree gchar            *code = g_strstrip (g_strdup (command));
    g_autofree gchar            *quoted = NULL;
    g_autofree gchar            *at = NULL;
    MMMtkCodeKind                kind = MM_MTK_CODE_USSD;
    UssdContext                 *ctx;

    /* after a cancelled service code the modem is still busy with it */
    if (self->priv->ussd_task || self->priv->ussd_port) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_IN_PROGRESS,
                                 "The modem is still busy with the previous code");
        return;
    }
    /* the reply to a question of the network is never a service code */
    if (state != MM_MODEM_3GPP_USSD_SESSION_STATE_USER_RESPONSE)
        kind = mm_mtk_code_parse (code, &service);
    if (kind == MM_MTK_CODE_LOCAL) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                                 "This code is not for the network, use the settings of the phone");
        return;
    }
    if (kind == MM_MTK_CODE_USSD && !(quoted = mm_mtk_ussd_quote (code))) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS,
                                 "The text is empty, too long or has characters that cannot be sent");
        return;
    }

    ctx = g_new0 (UssdContext, 1);
    ctx->service = g_steal_pointer (&service);
    g_task_set_task_data (task, ctx, (GDestroyNotify) ussd_context_free);
    self->priv->ussd_task = g_object_ref (task);
    ussd_set_state (self, MM_MODEM_3GPP_USSD_SESSION_STATE_ACTIVE);

    if (ctx->service) {
        ussd_send_service (self, task);
        return;
    }
    at = g_strdup_printf ("+ECUSD=2,1,\"%s\",%d", quoted, MM_MODEM_GSM_USSD_SCHEME_7BIT);
    mm_base_modem_at_command (MM_BASE_MODEM (self), at, USSD_COMMAND_TIMEOUT, FALSE,
                              (GAsyncReadyCallback) ussd_command_ready, g_object_ref (task));
}

static gboolean
ussd_cancel_finish (MMIfaceModem3gppUssd  *self,
                    GAsyncResult          *res,
                    GError               **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
ussd_cancel (MMIfaceModem3gppUssd *iface,
             GAsyncReadyCallback   callback,
             gpointer              user_data)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (iface);
    g_autoptr(GTask)          task = g_task_new (self, NULL, callback, user_data);
    gboolean                  service = FALSE;

    if (self->priv->ussd_task) {
        service = !!((UssdContext *) g_task_get_task_data (self->priv->ussd_task))->service;
        ussd_done (self, MM_MODEM_3GPP_USSD_SESSION_STATE_IDLE, NULL,
                   g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_CANCELLED, "Cancelled"));
    } else if (mm_iface_modem_3gpp_ussd_get_state (iface) != MM_MODEM_3GPP_USSD_SESSION_STATE_USER_RESPONSE) {
        g_task_return_boolean (task, TRUE);
        return;
    }
    ussd_set_state (self, MM_MODEM_3GPP_USSD_SESSION_STATE_IDLE);
    /* The caller does not wait for the modem: there is nothing to do when it refuses, with no session left. A service
     * code cannot be taken back, it goes on without anyone waiting for it. */
    if (!service)
        ussd_end_session (self);
    g_task_return_boolean (task, TRUE);
}

static gboolean
ussd_setup_cleanup_finish (MMIfaceModem3gppUssd  *self,
                           GAsyncResult          *res,
                           GError               **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
ussd_set_handlers (MMBroadbandModemMtkEccci *self,
                   gboolean                  enable)
{
    MMPortSerialAt *ports[2];
    guint           i;

    ports[0] = mm_base_modem_peek_port_primary (MM_BASE_MODEM (self));
    ports[1] = mm_base_modem_peek_port_secondary (MM_BASE_MODEM (self));
    for (i = 0; i < G_N_ELEMENTS (ports); i++)
        if (ports[i])
            mm_port_serial_at_add_unsolicited_msg_handler (ports[i], self->priv->cusd_regex,
                                                           enable ? (MMPortSerialAtUnsolicitedMsgFn) cusd_received : NULL,
                                                           enable ? self : NULL, NULL);
}

static void
ussd_setup_unsolicited_events (MMIfaceModem3gppUssd *self,
                               GAsyncReadyCallback   callback,
                               gpointer              user_data)
{
    g_autoptr(GTask) task = g_task_new (self, NULL, callback, user_data);

    ussd_set_handlers (MM_BROADBAND_MODEM_MTK_ECCCI (self), TRUE);
    g_task_return_boolean (task, TRUE);
}

static void
ussd_cleanup_unsolicited_events (MMIfaceModem3gppUssd *iface,
                                 GAsyncReadyCallback   callback,
                                 gpointer              user_data)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (iface);
    g_autoptr(GTask)          task = g_task_new (self, NULL, callback, user_data);

    ussd_set_handlers (self, FALSE);
    if (self->priv->ussd_task)
        ussd_done (self, MM_MODEM_3GPP_USSD_SESSION_STATE_IDLE, NULL,
                   g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_ABORTED, "The modem was switched off"));
    g_task_return_boolean (task, TRUE);
}

/*****************************************************************************/
/* Disabling (flight mode)
 *
 * ModemManager disconnects the bearers first and disables the interfaces
 * after that. The registration at IMS has to end while its bearer is still
 * there. */

static gboolean
modem_disable_finish (MMBaseModem   *self,
                      GAsyncResult  *res,
                      GError       **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
parent_disable_ready (MMBaseModem  *self,
                      GAsyncResult *res,
                      GTask        *task)
{
    GError *error = NULL;

    if (!MM_BASE_MODEM_CLASS (mm_broadband_modem_mtk_eccci_parent_class)->disable_finish (self, res, &error))
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
ims_stop_ready (MMBroadbandModemMtkEccci *self,
                GAsyncResult             *res,
                GTask                    *task)
{
    mm_ims_mtk_eccci_stop_finish (self, res);
    MM_BASE_MODEM_CLASS (mm_broadband_modem_mtk_eccci_parent_class)->disable (
        MM_BASE_MODEM (self), g_task_get_cancellable (task), (GAsyncReadyCallback) parent_disable_ready, task);
}

static void
modem_disable (MMBaseModem         *self,
               GCancellable        *cancellable,
               GAsyncReadyCallback  callback,
               gpointer             user_data)
{
    mm_ims_mtk_eccci_stop (MM_BROADBAND_MODEM_MTK_ECCCI (self), (GAsyncReadyCallback) ims_stop_ready,
                           g_task_new (self, cancellable, callback, user_data));
}

/*****************************************************************************/

MMBroadbandModemMtkEccci *
mm_broadband_modem_mtk_eccci_new (const gchar  *device,
                                  const gchar  *physdev,
                                  const gchar **drivers,
                                  const gchar  *plugin,
                                  guint16       vendor_id,
                                  guint16       product_id)
{
    MMBroadbandModemMtkEccci *self;
    guint                     sim = 0;

    /* dual SIM: device (physdev uid) mtk-eccci-sim1 or -sim2 */
    if (device && g_str_has_prefix (device, "mtk-eccci-sim"))
        sim = (guint) atoi (device + strlen ("mtk-eccci-sim"));
    if (sim != 1 && sim != 2)
        sim = 0;
    self = g_object_new (MM_TYPE_BROADBAND_MODEM_MTK_ECCCI,
                         MM_BASE_MODEM_DEVICE, device,
                         MM_BASE_MODEM_PHYSDEV, physdev,
                         MM_BASE_MODEM_DRIVERS, drivers,
                         MM_BASE_MODEM_PLUGIN, plugin,
                         MM_BASE_MODEM_VENDOR_ID, vendor_id,
                         MM_BASE_MODEM_PRODUCT_ID, product_id,
                         /* data only over the ccmni net ports; the modem object of the SIM
                          * that is not the data SIM has none, its AT port stands in as data
                          * port (ModemManager needs one) and bearers are refused */
                         MM_BASE_MODEM_DATA_NET_SUPPORTED, TRUE,
                         MM_BASE_MODEM_DATA_TTY_SUPPORTED, (sim && sim != data_sim ()),
                         MM_IFACE_MODEM_SIM_HOT_SWAP_SUPPORTED, TRUE,
                         NULL);
    self->priv->sim = sim;
    modem_objects = g_list_append (modem_objects, self);
    return self;
}

static void
mm_broadband_modem_mtk_eccci_init (MMBroadbandModemMtkEccci *self)
{
    self->priv = mm_broadband_modem_mtk_eccci_get_instance_private (self);
    self->priv->pdn_act_aid = -1;
    self->priv->pdn_act_regex = g_regex_new (PDN_ACT_REGEX, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    g_assert (self->priv->pdn_act_regex);
    self->priv->eif_id = -1;
    self->priv->eif_regex = g_regex_new (EIF_REGEX, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    g_assert (self->priv->eif_regex);
    self->priv->ignored_urc_regex = g_regex_new (IGNORED_URC_REGEX, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    g_assert (self->priv->ignored_urc_regex);
    self->priv->cen_regex = g_regex_new (CEN_REGEX, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    g_assert (self->priv->cen_regex);
    self->priv->ecpi_regex = g_regex_new (ECPI_REGEX, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    g_assert (self->priv->ecpi_regex);
    self->priv->eaic_regex = g_regex_new (EAIC_REGEX, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    g_assert (self->priv->eaic_regex);
    self->priv->ccwa_regex = g_regex_new (CCWA_REGEX, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    g_assert (self->priv->ccwa_regex);
    self->priv->call_end_regex = g_regex_new (CALL_END_REGEX, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    self->priv->call_end_urc_regex = g_regex_new (CALL_END_URC_REGEX, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    g_assert (self->priv->call_end_urc_regex);
    g_assert (self->priv->call_end_regex);
    self->priv->cmt_regex = g_regex_new (CMT_REGEX, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    g_assert (self->priv->cmt_regex);
    self->priv->esims_regex = g_regex_new (ESIMS_REGEX, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    g_assert (self->priv->esims_regex);
    self->priv->sim_urc_regex = g_regex_new (SIM_URC_REGEX, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    g_assert (self->priv->sim_urc_regex);
    self->priv->sbp_regex = g_regex_new (SBP_REGEX, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    g_assert (self->priv->sbp_regex);
    self->priv->cusd_regex = g_regex_new (CUSD_REGEX, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    g_assert (self->priv->cusd_regex);
    self->priv->clip_reply_regex = g_regex_new (CLIP_REPLY_REGEX, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    g_assert (self->priv->clip_reply_regex);
}

static void
dispose (GObject *object)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (object);

    mm_ims_mtk_eccci_dispose (self);
    modem_objects = g_list_remove (modem_objects, self);
    g_clear_weak_pointer (&self->priv->nw_urc);
    g_clear_weak_pointer (&self->priv->nw_cmd);
    G_OBJECT_CLASS (mm_broadband_modem_mtk_eccci_parent_class)->dispose (object);
}

static void
finalize (GObject *object)
{
    MMBroadbandModemMtkEccci *self = MM_BROADBAND_MODEM_MTK_ECCCI (object);

    if (self->priv->esims_port) {
        mm_port_serial_close (MM_PORT_SERIAL (self->priv->esims_port));
        g_clear_object (&self->priv->esims_port);
    }
    if (self->priv->call_sync_id)
        g_source_remove (self->priv->call_sync_id);
    g_regex_unref (self->priv->pdn_act_regex);
    g_regex_unref (self->priv->eif_regex);
    g_regex_unref (self->priv->ignored_urc_regex);
    g_regex_unref (self->priv->cen_regex);
    g_regex_unref (self->priv->ecpi_regex);
    g_regex_unref (self->priv->eaic_regex);
    g_regex_unref (self->priv->ccwa_regex);
    g_regex_unref (self->priv->call_end_regex);
    g_regex_unref (self->priv->call_end_urc_regex);
    g_regex_unref (self->priv->cmt_regex);
    g_regex_unref (self->priv->esims_regex);
    g_regex_unref (self->priv->sim_urc_regex);
    g_regex_unref (self->priv->sbp_regex);
    g_regex_unref (self->priv->cusd_regex);
    g_regex_unref (self->priv->clip_reply_regex);
    if (self->priv->ussd_timer)
        g_source_remove (self->priv->ussd_timer);
    g_free (self->priv->ia_apn);
    g_free (self->priv->ia_protocol);
    g_clear_pointer (&self->priv->table_extra, mm_broadband_modem_mtk_eccci_apn_entry_free);
    g_clear_pointer (&self->priv->table_ims, mm_broadband_modem_mtk_eccci_apn_entry_free);
    g_list_free_full (self->priv->eif_reports, (GDestroyNotify) eif_report_free);
    G_OBJECT_CLASS (mm_broadband_modem_mtk_eccci_parent_class)->finalize (object);
}

static void
iface_modem_init (MMIfaceModemInterface *iface)
{
    iface_modem_parent = g_type_interface_peek_parent (iface);

    iface->create_bearer = modem_create_bearer;
    iface->create_bearer_finish = modem_create_bearer_finish;
    iface->load_model = modem_load_model;
    iface->load_model_finish = modem_load_model_finish;
    iface->modem_power_up = modem_power_up;
    iface->modem_power_up_finish = modem_power_up_finish;
    iface->modem_power_down = modem_power_down;
    iface->modem_power_down_finish = modem_power_down_finish;
    iface->setup_sim_hot_swap = modem_setup_sim_hot_swap;
    iface->setup_sim_hot_swap_finish = modem_setup_sim_hot_swap_finish;
    iface->cleanup_sim_hot_swap = modem_cleanup_sim_hot_swap;
    iface->load_sim_slots = modem_load_sim_slots;
    iface->load_sim_slots_finish = modem_load_sim_slots_finish;
}

static void
iface_modem_3gpp_init (MMIfaceModem3gppInterface *iface)
{
    iface_modem_3gpp_parent = g_type_interface_peek_parent (iface);

    iface->register_in_network = modem_3gpp_register_in_network;
    iface->register_in_network_finish = modem_3gpp_register_in_network_finish;
    iface->set_packet_service_state = modem_3gpp_set_packet_service_state;
    iface->set_packet_service_state_finish = modem_3gpp_set_packet_service_state_finish;
    /* the attach APN per SIM instead of the generic +CGDCONT profiles (see "Attach APN and APN table") */
    iface->load_initial_eps_bearer = modem_3gpp_load_initial_eps_bearer;
    iface->load_initial_eps_bearer_finish = modem_3gpp_load_initial_eps_bearer_finish;
    iface->load_initial_eps_bearer_settings = modem_3gpp_load_initial_eps_bearer_settings;
    iface->load_initial_eps_bearer_settings_finish = modem_3gpp_load_initial_eps_bearer_settings_finish;
    iface->set_initial_eps_bearer_settings = modem_3gpp_set_initial_eps_bearer_settings;
    iface->set_initial_eps_bearer_settings_finish = modem_3gpp_set_initial_eps_bearer_settings_finish;
}

static void
iface_modem_3gpp_profile_manager_init (MMIfaceModem3gppProfileManagerInterface *iface)
{
    /* "set profile" would deactivate an active context (+CGACT=0) before
     * storing: skip that step, storing fails anyway */
    iface->check_activated_profile = NULL;
    iface->check_activated_profile_finish = NULL;
    iface->deactivate_profile = NULL;
    iface->deactivate_profile_finish = NULL;
    iface->store_profile = profile_manager_store_profile;
    iface->store_profile_finish = profile_manager_store_profile_finish;
    /* deleting is a +CGDCONT=<cid> write as well */
    iface->delete_profile = NULL;
    iface->delete_profile_finish = NULL;
}

static void
iface_modem_3gpp_ussd_init (MMIfaceModem3gppUssdInterface *iface)
{
    iface->send = ussd_send;
    iface->send_finish = ussd_send_finish;
    iface->cancel = ussd_cancel;
    iface->cancel_finish = ussd_cancel_finish;
    iface->setup_unsolicited_events = ussd_setup_unsolicited_events;
    iface->setup_unsolicited_events_finish = ussd_setup_cleanup_finish;
    iface->cleanup_unsolicited_events = ussd_cleanup_unsolicited_events;
    iface->cleanup_unsolicited_events_finish = ussd_setup_cleanup_finish;
}

static void
iface_modem_messaging_init (MMIfaceModemMessagingInterface *iface)
{
    iface_modem_messaging_parent = g_type_interface_peek_parent (iface);

    iface->check_support = messaging_check_support;
    iface->check_support_finish = messaging_check_support_finish;
    iface->load_supported_storages = messaging_load_supported_storages;
    iface->load_supported_storages_finish = messaging_load_supported_storages_finish;
    iface->init_current_storages = iface_modem_messaging_parent->init_current_storages;
    iface->init_current_storages_finish = messaging_init_current_storages_finish;
    iface->setup_unsolicited_events = messaging_setup_unsolicited_events;
    iface->setup_unsolicited_events_finish = messaging_setup_unsolicited_events_finish;
    iface->cleanup_unsolicited_events = messaging_cleanup_unsolicited_events;
    iface->cleanup_unsolicited_events_finish = messaging_cleanup_unsolicited_events_finish;
    iface->enable_unsolicited_events = messaging_enable_unsolicited_events;
    iface->enable_unsolicited_events_finish = messaging_enable_unsolicited_events_finish;
}

static void
iface_modem_voice_init (MMIfaceModemVoiceInterface *iface)
{
    iface_modem_voice_parent = g_type_interface_peek_parent (iface);

    iface->check_support = voice_check_support;
    iface->check_support_finish = voice_check_support_finish;
    iface->setup_unsolicited_events = voice_setup_unsolicited_events;
    iface->setup_unsolicited_events_finish = voice_task_finish;
    iface->cleanup_unsolicited_events = voice_cleanup_unsolicited_events;
    iface->setup_in_call_unsolicited_events = voice_setup_in_call_unsolicited_events;
    iface->setup_in_call_unsolicited_events_finish = voice_task_finish;
    iface->enable_unsolicited_events = voice_enable_unsolicited_events;
    iface->enable_unsolicited_events_finish = voice_enable_unsolicited_events_finish;
    iface->hold_and_accept = voice_hold_and_accept;
    iface->hold_and_accept_finish = voice_task_finish;
    iface->hangup_and_accept = voice_hangup_and_accept;
    iface->hangup_and_accept_finish = voice_task_finish;
    iface->hangup_all = voice_hangup_all;
    iface->hangup_all_finish = voice_task_finish;
    iface->create_call = voice_create_call;
    iface->load_call_list = voice_load_call_list;
    iface->load_call_list_finish = voice_load_call_list_finish;
}

static void
mm_broadband_modem_mtk_eccci_class_init (MMBroadbandModemMtkEccciClass *klass)
{
    GObjectClass          *object_class = G_OBJECT_CLASS (klass);
    MMBroadbandModemClass *broadband_modem_class = MM_BROADBAND_MODEM_CLASS (klass);

    object_class->dispose = dispose;
    object_class->finalize = finalize;
    MM_BASE_MODEM_CLASS (klass)->disable = modem_disable;
    MM_BASE_MODEM_CLASS (klass)->disable_finish = modem_disable_finish;
#if defined WITH_SUSPEND_RESUME
    MM_BASE_MODEM_CLASS (klass)->sync = modem_sync;
    MM_BASE_MODEM_CLASS (klass)->sync_finish = modem_sync_finish;
#endif
    broadband_modem_class->setup_ports = setup_ports;
    broadband_modem_class->initialization_started = initialization_started;
    broadband_modem_class->initialization_started_finish = initialization_started_finish;
}
