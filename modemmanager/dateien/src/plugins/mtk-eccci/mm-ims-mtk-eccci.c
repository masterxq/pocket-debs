/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Voice over LTE: the registration at IMS
 *
 * The modem has no IMS stack this could use. A service of its own (imsd)
 * registers over SIP; it gets from here what only the owner of the modem has:
 * the bearer for IMS, its addresses, the answers of the SIM card and whether
 * there is a network. One of these per modem object, so per SIM.
 *
 * Nothing at all happens without the phone model offering voice over LTE,
 * without the service installed (its directory for the channel), without an AT
 * channel for the card or without the wish for this SIM: the commands to the
 * modem are the same as ever.
 *
 * Set up, with the wish and the service connected, registered in the home
 * network on LTE and no call on either SIM:
 *
 *   CHECKING    does the card answer on its channel?
 *   CONNECTING  bearer with the APN type ims, with a PDN of its own
 *   ADDRESS     net device up (mm-ims-netdev-mtk-eccci.c), wait for the
 *               router advertisement; the bearer made the device safe before
 *   RUNNING     a generation: "session" to the service, which registers
 *
 * Taken down in the reverse order:
 *
 *   STOPPING    "stop" to the service: it deregisters, clears its IPsec
 *               entries and its route, and says "stopped"; STOP_LIMIT at most
 *   RELEASING   net device down, then the bearer is disconnected; it leaves
 *               the device as it was before
 *
 * Without the card or the PDN nothing can be told to the network any more and
 * nobody waits.
 *
 * A failed attempt is repeated after RETRY_FIRST s, twice that the next time,
 * up to RETRY_MAX; the timer does not wake the phone. If the service goes
 * away the bearer stays, and it gets the same session when it is back.
 *
 * The modem carries the sound of a call by itself when it knows the bearer for
 * it. The network adds a dedicated one to the PDN during a call: its identity
 * goes to the service at once, and also when it is gone ("Bearer for the
 * sound"). Between calls the modem is not asked anything.
 *
 * Voice is "yes" only when the service says that it can make calls, which
 * needs a way for their sound. Until then calls are circuit switched and the
 * service refuses the ones that come over IMS. The calls themselves are in
 * mm-ims-calls-mtk-eccci.c. The wish for IMS does not end one: ModemManager
 * passes on a change only when this SIM has no call.
 */

#include <config.h>

#include <string.h>

#include <ModemManager.h>
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-base-bearer.h"
#include "mm-base-modem-at.h"
#include "mm-broadband-bearer-mtk-eccci.h"
#include "mm-base-call.h"
#include "mm-base-sim.h"
#include "mm-bearer-list.h"
#include "mm-call-list.h"
#include "mm-iface-modem.h"
#include "mm-iface-modem-3gpp.h"
#include "mm-iface-modem-voice.h"
#include "mm-ims-calls-mtk-eccci.h"
#include "mm-ims-card-mtk-eccci.h"
#include "mm-ims-channel-mtk-eccci.h"
#include "mm-ims-mtk-eccci.h"
#include "mm-ims-netdev-mtk-eccci.h"
#include "mm-log-object.h"
#include "mm-modem-helpers.h"

#define IMS_APN          "ims"
#define ADDRESS_TIMEOUT  30   /* seconds */
#define STOP_LIMIT       3000 /* ms, with a network to deregister from */
#define STOP_LIMIT_SHORT 1000
#define RETRY_FIRST      30   /* seconds */
#define RETRY_MAX        1920
#define RETRY_NETWORK    5    /* the network is back */
#define SETTLE_HOME      1    /* registration and access technology are reported one after the other */
#define MAX_PCSCF        8
#define MAX_EMERGENCY    16

typedef enum {
    STATE_IDLE,
    STATE_CHECKING,
    STATE_CONNECTING,
    STATE_ADDRESS,
    STATE_RUNNING,
    STATE_STOPPING,
    STATE_RELEASING
} State;

static const gchar *state_names[] = {
    "idle", "checking the SIM card", "connecting", "waiting for an address", "running", "stopping", "releasing"
};

typedef struct {
    MMBroadbandModemMtkEccci *modem; /* not a reference */
    /* both or none: without them there is no IMS, only the calls of this SIM count for the other one */
    MMImsCardMtkEccci        *card;
    MMImsChannelMtkEccci     *channel;
    MMImsCallsMtkEccci       *calls;

    gboolean                  enabled;
    gboolean                  desired;
    gboolean                  stopped; /* until the modem is enabled again */
    gboolean                  watching_network;
    gboolean                  service; /* registered on LTE */
    gboolean                  home;    /* the same at the own provider, for SETTLE_HOME */
    guint                     home_id;
    gboolean                  seen;    /* the IMS service was connected since the modem was enabled */
    gboolean                  version_differs;

    State                     state;
    guint                     attempt; /* counts them and the generations, results of an earlier one are dropped */
    guint                     timer;   /* of the state */
    MMBaseBearer             *bearer;
    gchar                    *dev;
    gchar                    *address;
    gchar                    *pcscf;
    GList                    *stop_tasks;

    guint                     voice_cid;   /* the dedicated bearer of the PDN, 0: none */
    guint                     voice_ebi;   /* 0: none, or not known yet */
    gboolean                  voice_asked;

    guint                     evaluate_id;
    guint                     retry_id;
    guint                     retry_delay;
    MMImsReason               failed; /* why the last attempt did */

    GObject                  *calls_watch; /* owner of the signal handlers, while something waits for the end of a call */
    gboolean                  wish_waits;

    MMImsStatus               status;
    MMImsAnswer               voice;       /* as the service said */
    gboolean                  calls_ready;
} Ims;

static GList *all; /* Ims of all modem objects */

static GQuark
ims_quark (void)
{
    static GQuark quark;

    if (!quark)
        quark = g_quark_from_static_string ("mtk-eccci-ims");
    return quark;
}

/* NULL: no IMS, or the modem object is going away */
static Ims *
peek_ims (gpointer modem)
{
    Ims *ims = g_object_get_qdata (G_OBJECT (modem), ims_quark ());

    return (ims && ims->channel) ? ims : NULL;
}

static void evaluate      (Ims *ims);
static void evaluate_soon (Ims *ims);
static void watch_dedicated (Ims *ims, gboolean on);

/*****************************************************************************/
/* Status for the clients */

static void
publish (Ims               *ims,
         const MMImsStatus *status)
{
    MMImsStatus now = *status;

    if (now.voice == MM_IMS_YES && !ims->calls_ready)
        now.voice = MM_IMS_NO;
    now.supported = (now.registration == MM_IMS_YES) ? MM_IMS_YES : ims->status.supported;
    ims->status = now;
    /* one without a change is no signal for the clients */
    mm_iface_modem_ims_update_status (MM_IFACE_MODEM_IMS (ims->modem), MM_IMS_ACCESS_LTE, &now);
}

static void
publish_state (Ims         *ims,
               MMImsAnswer  registration,
               MMImsReason  reason)
{
    MMImsStatus status = {
        .registration = registration,
        .voice = (registration == MM_IMS_UNKNOWN) ? MM_IMS_UNKNOWN : MM_IMS_NO,
        .reason = reason,
    };

    publish (ims, &status);
}

/* While there is no generation the service could speak for */
static void
publish_waiting (Ims *ims)
{
    if (!ims->desired)
        publish_state (ims, MM_IMS_NO, MM_IMS_REASON_NONE);
    else if (ims->version_differs)
        publish_state (ims, MM_IMS_NO, MM_IMS_REASON_VERSION_MISMATCH);
    else if (!mm_ims_channel_mtk_eccci_is_connected (ims->channel)) {
        if (ims->seen)
            publish_state (ims, MM_IMS_UNKNOWN, MM_IMS_REASON_UNKNOWN);
        else
            publish_state (ims, MM_IMS_NO, MM_IMS_REASON_NOT_SUPPORTED);
    } else if (!ims->home)
        publish_state (ims, MM_IMS_NO, MM_IMS_REASON_NO_NETWORK);
    else if (ims->retry_id)
        publish_state (ims, MM_IMS_NO, ims->failed);
    else
        publish_state (ims, MM_IMS_PENDING, MM_IMS_REASON_NONE);
}

/*****************************************************************************/
/* Calls
 *
 * While one SIM has a call the other one has no radio for anything else, and
 * the call must not be disturbed. Nothing is begun then. */

static void
count_call (MMBaseCall *call,
            guint      *n)
{
    MMCallState state = mm_base_call_get_state (call);

    if (state != MM_CALL_STATE_TERMINATED && state != MM_CALL_STATE_UNKNOWN)
        (*n)++;
}

static gboolean
has_calls (Ims *ims)
{
    g_autoptr(MMCallList) list = NULL;
    guint                 n = 0;

    g_object_get (ims->modem, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
    if (list)
        mm_call_list_foreach (list, (MMCallListForeachFunc) count_call, &n);
    return n > 0;
}

static gboolean
others_have_calls (Ims *ims)
{
    GList *l;

    for (l = all; l; l = g_list_next (l))
        if (l->data != ims && has_calls (l->data))
            return TRUE;
    return FALSE;
}

static void
calls_lost (Ims *ims)
{
    ims->calls_ready = FALSE;
    if (ims->calls)
        mm_ims_calls_mtk_eccci_lost (ims->calls);
}

static void
calls_changed (GObject *watch)
{
    evaluate_soon (g_object_get_data (watch, "ims"));
}

static void
watch_call (MMBaseCall *call,
            GObject    *watch)
{
    g_signal_connect_object (call, "state-changed", G_CALLBACK (calls_changed), watch, G_CONNECT_SWAPPED);
}

static void
watched_call_added (MMCallList  *list,
                    const gchar *path,
                    gboolean     received,
                    GObject     *watch)
{
    MMBaseCall *call = mm_call_list_get_call (list, path);

    if (call)
        watch_call (call, watch);
}

/* Evaluates again with each change, until there is no call any more */
static void
watch_calls (Ims *ims)
{
    GList *l;

    if (ims->calls_watch)
        return;
    ims->calls_watch = g_object_new (G_TYPE_OBJECT, NULL);
    g_object_set_data (ims->calls_watch, "ims", ims);
    for (l = all; l; l = g_list_next (l)) {
        g_autoptr(MMCallList) list = NULL;

        g_object_get (((Ims *) l->data)->modem, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
        if (!list)
            continue;
        mm_call_list_foreach (list, (MMCallListForeachFunc) watch_call, ims->calls_watch);
        g_signal_connect_object (list, MM_CALL_ADDED, G_CALLBACK (watched_call_added), ims->calls_watch, 0);
        g_signal_connect_object (list, MM_CALL_DELETED, G_CALLBACK (calls_changed), ims->calls_watch, G_CONNECT_SWAPPED);
    }
}

/*****************************************************************************/
/* Timers */

static void
clear_timer (guint *id)
{
    if (*id) {
        g_source_remove (*id);
        *id = 0;
    }
}

static gboolean
retry_cb (Ims *ims)
{
    ims->retry_id = 0;
    evaluate (ims);
    return G_SOURCE_REMOVE;
}

static void
retry_later (Ims         *ims,
             MMImsReason  reason)
{
    ims->failed = reason;
    clear_timer (&ims->retry_id);
    ims->retry_delay = ims->retry_delay ? MIN (ims->retry_delay * 2, RETRY_MAX) : RETRY_FIRST;
    ims->retry_id = g_timeout_add_seconds (ims->retry_delay, (GSourceFunc) retry_cb, ims);
}

static void
forget_failures (Ims *ims)
{
    clear_timer (&ims->retry_id);
    ims->retry_delay = 0;
}

static void
set_state (Ims   *ims,
           State  state)
{
    clear_timer (&ims->timer);
    if (ims->state != state)
        mm_obj_dbg (ims->modem, "IMS: %s", state_names[state]);
    ims->state = state;
}

/*****************************************************************************/
/* Taking down */

static void
return_stop_tasks (Ims *ims)
{
    GList *tasks = g_steal_pointer (&ims->stop_tasks);
    GList *l;

    for (l = tasks; l; l = g_list_next (l)) {
        g_task_return_boolean (l->data, TRUE);
        g_object_unref (l->data);
    }
    g_list_free (tasks);
}

static void
release_done (Ims *ims)
{
    set_state (ims, STATE_IDLE);
    if (!ims->desired && ims->bearer) {
        g_autoptr(MMBearerList) list = NULL;

        g_object_get (ims->modem, MM_IFACE_MODEM_BEARER_LIST, &list, NULL);
        if (list)
            mm_bearer_list_delete_bearer (list, mm_base_bearer_get_path (ims->bearer), NULL);
        g_clear_object (&ims->bearer);
    }
    return_stop_tasks (ims);
    evaluate_soon (ims);
}

static void
bearer_disconnect_ready (MMBaseBearer *bearer,
                         GAsyncResult *res,
                         GObject      *modem)
{
    g_autoptr(GError)  error = NULL;
    Ims               *ims = peek_ims (modem);

    if (!mm_base_bearer_disconnect_finish (bearer, res, &error))
        mm_obj_warn (modem, "IMS: bearer not disconnected: %s", error->message);
    if (ims && ims->state == STATE_RELEASING)
        release_done (ims);
    g_object_unref (modem);
}

/* The bearer has it, as long as its PDN is there */
static MMImsNetdevMtkEccci *
peek_netdev (Ims *ims)
{
    return ims->bearer ? mm_broadband_bearer_mtk_eccci_peek_ims_netdev (MM_BROADBAND_BEARER_MTK_ECCCI (ims->bearer)) : NULL;
}

static void
clear_netdev (Ims *ims)
{
    MMImsNetdevMtkEccci *netdev = peek_netdev (ims);

    if (netdev)
        mm_ims_netdev_mtk_eccci_stop (netdev);
    g_clear_pointer (&ims->dev, g_free);
    g_clear_pointer (&ims->address, g_free);
    g_clear_pointer (&ims->pcscf, g_free);
}

static void
release (Ims *ims)
{
    ims->attempt++;
    watch_dedicated (ims, FALSE);
    mm_ims_channel_mtk_eccci_end_generation (ims->channel);
    calls_lost (ims);
    clear_netdev (ims);
    set_state (ims, STATE_RELEASING);
    if (ims->bearer && mm_base_bearer_get_status (ims->bearer) != MM_BEARER_STATUS_DISCONNECTED)
        mm_base_bearer_disconnect (ims->bearer, (GAsyncReadyCallback) bearer_disconnect_ready, g_object_ref (ims->modem));
    else
        release_done (ims);
}

static gboolean
stop_limit_cb (Ims *ims)
{
    ims->timer = 0;
    mm_obj_warn (ims->modem, "IMS: the service did not end the registration in time");
    release (ims);
    return G_SOURCE_REMOVE;
}

/* reason: as in the channel; carries: card and PDN are still there */
static void
take_down (Ims         *ims,
           const gchar *reason,
           gboolean     carries)
{
    guint limit;

    switch (ims->state) {
    case STATE_CHECKING:
    case STATE_CONNECTING:
    case STATE_ADDRESS:
        release (ims);
        break;
    case STATE_STOPPING:
        /* asked before, but now there is nothing to wait for */
        if (!carries)
            release (ims);
        break;
    case STATE_RUNNING:
        mm_obj_info (ims->modem, "IMS: ending the registration (%s)", reason);
        /* without a radio the service has only to clear up */
        limit = !carries ? 0 : (ims->service && !others_have_calls (ims)) ? STOP_LIMIT : STOP_LIMIT_SHORT;
        mm_ims_channel_mtk_eccci_send_stop (ims->channel, reason, limit == STOP_LIMIT, limit);
        if (!limit || !mm_ims_channel_mtk_eccci_is_connected (ims->channel)) {
            release (ims);
            break;
        }
        set_state (ims, STATE_STOPPING);
        ims->timer = g_timeout_add (limit, (GSourceFunc) stop_limit_cb, ims);
        break;
    case STATE_IDLE:
    case STATE_RELEASING:
    default:
        break;
    }
}

/* This attempt has failed, or what it had is gone */
static void
give_up (Ims         *ims,
         MMImsReason  reason,
         const gchar *stop_reason,
         gboolean     carries)
{
    retry_later (ims, reason);
    take_down (ims, stop_reason, carries);
    publish_waiting (ims);
}

/*****************************************************************************/
/* Session */

static gboolean
all_digits (const gchar *str,
            gsize        least,
            gsize        most)
{
    gsize len = str ? strspn (str, "0123456789") : 0;

    return len >= least && len <= most && !str[len];
}

/* The numbers on the card; the ones of the network are not reported by the modem (AT+CEN=0) */
static gchar *
emergency_numbers (MMBaseSim *sim)
{
    const gchar * const *numbers = mm_gdbus_sim_get_emergency_numbers (MM_GDBUS_SIM (sim));
    GString             *list = g_string_new (NULL);
    guint                n = 0;
    guint                i;

    for (i = 0; numbers && numbers[i] && n < MAX_EMERGENCY; i++)
        if (all_digits (numbers[i], 2, 15))
            g_string_append_printf (list, "%s%s", n++ ? "," : "", numbers[i]);
    return g_string_free (list, !n);
}

/* The id of the PDN, -1: none */
static gint
pdn_of (Ims   *ims,
        guint *ebi)
{
    *ebi = 0;
    return ims->bearer ? mm_broadband_bearer_mtk_eccci_get_pdn (MM_BROADBAND_BEARER_MTK_ECCCI (ims->bearer), ebi) : -1;
}

static void
send_net (Ims     *ims,
          guint64  id)
{
    guint ebi;

    pdn_of (ims, &ebi);
    mm_ims_channel_mtk_eccci_send_net (ims->channel, id, ims->service, ebi, ims->voice_ebi);
}

/* FALSE: the identity of the card is not known */
static gboolean
send_session (Ims *ims)
{
    g_autoptr(MMBaseSim)                sim = NULL;
    g_autoptr(MmGdbusModem3gppSkeleton) skeleton = NULL;
    g_autofree gchar                   *mcc = NULL;
    g_autofree gchar                   *emergency = NULL;
    const gchar                        *operator;
    MMImsChannelMtkEccciSession         session = { 0 };

    g_object_get (ims->modem, MM_IFACE_MODEM_SIM, &sim, MM_IFACE_MODEM_3GPP_DBUS_SKELETON, &skeleton, NULL);
    if (!sim)
        return FALSE;
    /* the length of the MNC is on the card (EF_AD) */
    operator = mm_gdbus_sim_get_operator_identifier (MM_GDBUS_SIM (sim));
    session.imsi = mm_gdbus_sim_get_imsi (MM_GDBUS_SIM (sim));
    if (!all_digits (operator, 5, 6) || !all_digits (session.imsi, 6, 15) || !g_str_has_prefix (session.imsi, operator))
        return FALSE;
    mcc = g_strndup (operator, 3);
    session.mcc = mcc;
    session.mnc = operator + 3;
    if (skeleton)
        session.imei = mm_gdbus_modem3gpp_get_imei (MM_GDBUS_MODEM3GPP (skeleton));
    if (!all_digits (session.imei, 15, 15))
        session.imei = NULL;
    emergency = emergency_numbers (sim);
    session.emergency = emergency;
    session.dev = ims->dev;
    session.address = ims->address;
    session.pcscf = ims->pcscf;
    pdn_of (ims, &session.ebi);
    mm_ims_channel_mtk_eccci_send_session (ims->channel, &session, ims->service);
    if (ims->voice_ebi)
        send_net (ims, 0);
    return TRUE;
}

static void
begin_session (Ims *ims)
{
    set_state (ims, STATE_RUNNING);
    ims->attempt++;
    watch_dedicated (ims, TRUE);
    mm_ims_channel_mtk_eccci_begin_generation (ims->channel);
    calls_lost (ims);
    if (!send_session (ims)) {
        mm_obj_warn (ims->modem, "IMS: no usable identity on the SIM card");
        give_up (ims, MM_IMS_REASON_ERROR, "bearer-lost", FALSE);
        return;
    }
    mm_obj_info (ims->modem, "IMS: the service can register on %s", ims->dev);
    publish_state (ims, MM_IMS_PENDING, MM_IMS_REASON_NONE);
}

/*****************************************************************************/
/* Bearer for the sound
 *
 * The network activates a dedicated bearer in the PDN for IMS for a call:
 *   +CGEV: NW ACT <p_cid>,<cid>,<event type>
 * and AT+CGSCONTRDP=<cid> has its identity. The modem can answer ATA only once
 * the service has set up the sound, so this must not wait on the command
 * channel: it goes over the channel of the messages.
 *
 * These messages are off while the phone sleeps and for some seconds after:
 * a call that has its sound and no bearer yet looks for one
 * (calls_needs_sound()). */

#define DEDICATED_REGEX "\\r\\n\\+CGEV:\\s*(?:NW|ME) (ACT|DEACT)\\s+(\\d+)\\s*,\\s*(\\d+)\\s*,\\s*\\d+[^\\r\\n]*\\r\\n"

typedef struct {
    GObject *modem;
    guint    attempt;
    guint    cid;   /* 0: whichever there is */
    gboolean again; /* asked with AT+CGCONTRDP */
} DedicatedContext;

static void
voice_bearer (Ims   *ims,
              guint  cid,
              guint  ebi)
{
    gboolean changed = ims->voice_ebi != ebi;

    ims->voice_cid = cid;
    ims->voice_ebi = ebi;
    if (!changed)
        return;
    mm_obj_info (ims->modem, "IMS: %s", ebi ? "the network has a bearer for the sound" : "the bearer for the sound is gone");
    send_net (ims, 0);
}

static void dedicated_ready (MMBaseModem *modem, GAsyncResult *res, DedicatedContext *ctx);

static void
dedicated_command (DedicatedContext *ctx,
                   const gchar      *cmd)
{
    MMBaseModem    *modem = MM_BASE_MODEM (ctx->modem);
    MMPortSerialAt *port = mm_base_modem_peek_port_secondary (modem);

    if (!port)
        port = mm_base_modem_peek_port_primary (modem);
    if (port) {
        mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (port), cmd, 5, FALSE, FALSE, NULL,
                                       (GAsyncReadyCallback) dedicated_ready, ctx);
        return;
    }
    g_object_unref (ctx->modem);
    g_free (ctx);
}

static void
dedicated_ready (MMBaseModem      *modem,
                 GAsyncResult     *res,
                 DedicatedContext *ctx)
{
    g_autoptr(GError)  error = NULL;
    Ims               *ims = peek_ims (modem);
    const gchar       *response = mm_base_modem_at_command_full_finish (modem, res, &error);
    guint              cid = ctx->cid;
    guint              ebi = 0;
    guint              pdn_ebi;
    gint               aid;

    if (ims && !cid)
        ims->voice_asked = FALSE;
    if (ims && ims->state == STATE_RUNNING && ims->attempt == ctx->attempt && !ims->voice_ebi && ims->voice_cid == cid) {
        aid = pdn_of (ims, &pdn_ebi);
        if (response && ctx->again) {
            g_autoptr(MMMtkEccciPdnDetails) details = mm_mtk_eccci_pdn_details_new (response, cid);

            ebi = details->ebi;
        } else if (response && aid >= 0)
            mm_mtk_eccci_parse_dedicated_bearer (response, (guint) aid, &cid, &ebi);
        if (ebi)
            voice_bearer (ims, cid, ebi);
        else if (cid && !ctx->again) {
            g_autofree gchar *cmd = g_strdup_printf ("+CGCONTRDP=%u", cid);

            ctx->again = TRUE;
            dedicated_command (ctx, cmd);
            return;
        } else if (cid)
            mm_obj_warn (modem, "IMS: the modem does not tell the identity of the bearer for the sound");
    }
    g_object_unref (ctx->modem);
    g_free (ctx);
}

/* cid 0: look whether there is one */
static void
ask_dedicated (Ims   *ims,
               guint  cid)
{
    DedicatedContext *ctx;
    g_autofree gchar *cmd = cid ? g_strdup_printf ("+CGSCONTRDP=%u", cid) : g_strdup ("+CGSCONTRDP");

    if (!cid) {
        if (ims->voice_asked || ims->voice_cid)
            return;
        ims->voice_asked = TRUE;
    }
    ctx = g_new0 (DedicatedContext, 1);
    ctx->modem = g_object_ref (G_OBJECT (ims->modem));
    ctx->attempt = ims->attempt;
    ctx->cid = cid;
    dedicated_command (ctx, cmd);
}

static void
dedicated_received (MMPortSerialAt *port,
                    GMatchInfo     *match_info,
                    GObject        *modem)
{
    g_autofree gchar *what = g_match_info_fetch (match_info, 1);
    Ims              *ims = peek_ims (modem);
    guint             p_cid = 0;
    guint             cid = 0;
    guint             ebi;

    if (!mm_get_uint_from_match_info (match_info, 2, &p_cid) || !mm_get_uint_from_match_info (match_info, 3, &cid) || !cid)
        return;
    /* all that ModemManager does with it */
    mm_obj_msg (modem, "secondary context %u of %u: %s", cid, p_cid, what);
    if (!ims || ims->state != STATE_RUNNING || pdn_of (ims, &ebi) != (gint) p_cid)
        return;
    if (g_str_equal (what, "DEACT")) {
        if (cid == ims->voice_cid)
            voice_bearer (ims, 0, 0);
        return;
    }
    /* a new one can have the id of the last one and another identity */
    if (cid == ims->voice_cid && !ims->voice_ebi)
        return;
    voice_bearer (ims, cid, 0);
    ask_dedicated (ims, cid);
}

/* While the service runs these messages come here instead of to the handler of ModemManager */
static void
watch_dedicated (Ims      *ims,
                 gboolean  on)
{
    g_autoptr(GRegex)  regex = g_regex_new (DEDICATED_REGEX, G_REGEX_RAW, 0, NULL);
    MMPortSerialAt    *ports[2];
    guint              i;

    ims->voice_cid = 0;
    ims->voice_ebi = 0;
    ims->voice_asked = FALSE;
    ports[0] = mm_base_modem_peek_port_primary (MM_BASE_MODEM (ims->modem));
    ports[1] = mm_base_modem_peek_port_secondary (MM_BASE_MODEM (ims->modem));
    for (i = 0; i < G_N_ELEMENTS (ports); i++) {
        if (!ports[i])
            continue;
        if (on)
            mm_port_serial_at_add_unsolicited_msg_handler (ports[i], regex,
                                                           (MMPortSerialAtUnsolicitedMsgFn) dedicated_received,
                                                           ims->modem, NULL);
        mm_port_serial_at_enable_unsolicited_msg_handler (ports[i], regex, on);
    }
}

/*****************************************************************************/
/* Setting up */

static gboolean
address_timeout_cb (Ims *ims)
{
    ims->timer = 0;
    mm_obj_warn (ims->modem, "IMS: no address on %s: no router advertisement", ims->dev);
    give_up (ims, MM_IMS_REASON_TIMEOUT, "bearer-lost", FALSE);
    return G_SOURCE_REMOVE;
}

static void
wait_for_address (Ims *ims)
{
    set_state (ims, STATE_ADDRESS);
    ims->timer = g_timeout_add_seconds (ADDRESS_TIMEOUT, (GSourceFunc) address_timeout_cb, ims);
}

static void
netdev_changed (MMImsNetdevMtkEccci *netdev,
                gpointer             user_data)
{
    Ims              *ims = user_data;
    g_autofree gchar *address = NULL;

    if (ims->state != STATE_ADDRESS && ims->state != STATE_RUNNING)
        return;
    if (ims->address) {
        g_autofree gchar *same = mm_ims_netdev_mtk_eccci_get_address (netdev, ims->address);

        if (same)
            return;
    }
    address = mm_ims_netdev_mtk_eccci_get_address (netdev, NULL);
    if (address) {
        /* another address is another generation, without a stop before it */
        g_free (ims->address);
        ims->address = g_steal_pointer (&address);
        begin_session (ims);
    } else if (ims->state == STATE_RUNNING) {
        mm_obj_info (ims->modem, "IMS: the address on %s is gone", ims->dev);
        mm_ims_channel_mtk_eccci_send_stop (ims->channel, "bearer-lost", FALSE, 0);
        mm_ims_channel_mtk_eccci_end_generation (ims->channel);
        calls_lost (ims);
        g_clear_pointer (&ims->address, g_free);
        wait_for_address (ims);
        publish_waiting (ims);
    }
}

static gchar *
config_get (GVariant    *config,
            const gchar *key)
{
    gchar *value = NULL;

    if (config)
        g_variant_lookup (config, key, "s", &value);
    return value;
}

static gchar *
pcscf_list (GVariant *config)
{
    GString *list = g_string_new (NULL);
    guint    i;

    for (i = 1; i <= MAX_PCSCF; i++) {
        g_autofree gchar *key = g_strdup_printf ("pcscf%u", i);
        g_autofree gchar *address = config_get (config, key);

        if (!address)
            break;
        g_string_append_printf (list, "%s%s", i > 1 ? "," : "", address);
    }
    return g_string_free (list, list->len == 0);
}

/* The bearer is connected */
static void
setup_netdev (Ims *ims)
{
    g_autoptr(GError)    error = NULL;
    g_autofree gchar    *address = NULL;
    MMImsNetdevMtkEccci *netdev = peek_netdev (ims);
    GVariant            *config;
    gboolean             ipv6;
    guint                mtu = 0;

    /* the family the P-CSCF has, IPv6 if both */
    config = mm_gdbus_bearer_get_ip6_config (MM_GDBUS_BEARER (ims->bearer));
    ims->pcscf = pcscf_list (config);
    ipv6 = !!ims->pcscf;
    if (!ipv6) {
        config = mm_gdbus_bearer_get_ip4_config (MM_GDBUS_BEARER (ims->bearer));
        ims->pcscf = pcscf_list (config);
    }
    address = config_get (config, "address");
    if (!ims->pcscf || !address) {
        mm_obj_warn (ims->modem, "IMS: the network gave no P-CSCF");
        give_up (ims, MM_IMS_REASON_DATA_REJECTED, "bearer-lost", FALSE);
        return;
    }
    g_variant_lookup (config, "mtu", "u", &mtu);
    ims->dev = g_strdup (mm_gdbus_bearer_get_interface (MM_GDBUS_BEARER (ims->bearer)));
    if (!netdev || !mm_ims_netdev_mtk_eccci_start (netdev, ipv6 ? NULL : address, ipv6 ? address : NULL, mtu,
                                                   netdev_changed, ims, &error)) {
        mm_obj_warn (ims->modem, "IMS: %s", error ? error->message : "no net device");
        give_up (ims, MM_IMS_REASON_ERROR, "bearer-lost", FALSE);
        return;
    }
    wait_for_address (ims);
    netdev_changed (netdev, ims);
}

static void
bearer_connect_ready (MMBaseBearer *bearer,
                      GAsyncResult *res,
                      GTask        *task)
{
    g_autoptr(GError)  error = NULL;
    Ims               *ims = peek_ims (g_task_get_source_object (task));
    gboolean           ok;

    ok = mm_base_bearer_connect_finish (bearer, res, &error);
    if (ims && ims->state == STATE_CONNECTING && ims->attempt == GPOINTER_TO_UINT (g_task_get_task_data (task))) {
        if (ok)
            setup_netdev (ims);
        else {
            mm_obj_warn (ims->modem, "IMS: no bearer: %s", error->message);
            give_up (ims, MM_IMS_REASON_DATA_REJECTED, "bearer-lost", FALSE);
        }
    }
    g_object_unref (task);
}

/* The PDN is gone without anyone here having asked for it */
static void
bearer_status_changed (MMBaseBearer *bearer,
                       GParamSpec   *pspec,
                       GObject      *modem)
{
    Ims *ims = peek_ims (modem);

    if (!ims || bearer != ims->bearer || mm_base_bearer_get_status (bearer) != MM_BEARER_STATUS_DISCONNECTED)
        return;
    if (ims->state == STATE_STOPPING)
        take_down (ims, "bearer-lost", FALSE);
    else if (ims->state == STATE_ADDRESS || ims->state == STATE_RUNNING) {
        mm_obj_info (ims->modem, "IMS: the bearer is gone");
        give_up (ims, MM_IMS_REASON_NO_NETWORK, "bearer-lost", FALSE);
    }
}

static void
connect_bearer (Ims *ims)
{
    GTask *task = g_task_new (ims->modem, NULL, NULL, NULL);

    g_task_set_task_data (task, GUINT_TO_POINTER (ims->attempt), NULL);
    mm_base_bearer_connect (ims->bearer, (GAsyncReadyCallback) bearer_connect_ready, task);
}

static void
create_bearer_ready (MMIfaceModem *modem,
                     GAsyncResult *res,
                     GTask        *task)
{
    g_autoptr(GError)        error = NULL;
    g_autoptr(MMBaseBearer)  bearer = mm_iface_modem_create_bearer_finish (modem, res, &error);
    Ims                     *ims = peek_ims (modem);

    if (ims && bearer) {
        g_set_object (&ims->bearer, bearer);
        g_signal_connect_object (bearer, "notify::" MM_BASE_BEARER_STATUS, G_CALLBACK (bearer_status_changed), modem, 0);
    }
    if (ims && ims->state == STATE_CONNECTING && ims->attempt == GPOINTER_TO_UINT (g_task_get_task_data (task))) {
        if (bearer)
            connect_bearer (ims);
        else {
            mm_obj_warn (modem, "IMS: no bearer: %s", error->message);
            give_up (ims, MM_IMS_REASON_ERROR, "bearer-lost", FALSE);
        }
    }
    g_object_unref (task);
}

/* A client can have deleted it */
static gboolean
have_bearer (Ims *ims)
{
    g_autoptr(MMBearerList) list = NULL;
    g_autoptr(MMBaseBearer) found = NULL;

    if (!ims->bearer)
        return FALSE;
    g_object_get (ims->modem, MM_IFACE_MODEM_BEARER_LIST, &list, NULL);
    if (list)
        found = mm_bearer_list_find_by_path (list, mm_base_bearer_get_path (ims->bearer));
    if (found != ims->bearer)
        g_clear_object (&ims->bearer);
    return !!ims->bearer;
}

static void
card_check_ready (MMImsCardMtkEccci *card,
                  GAsyncResult      *res,
                  GTask             *task)
{
    g_autoptr(GError)              error = NULL;
    g_autoptr(MMBearerProperties)  properties = NULL;
    GObject                       *modem = g_task_get_source_object (task);
    Ims                           *ims = peek_ims (modem);
    gboolean                       ok;

    ok = mm_ims_card_mtk_eccci_check_finish (card, res, &error);
    if (!ims || ims->state != STATE_CHECKING || ims->attempt != GPOINTER_TO_UINT (g_task_get_task_data (task))) {
        g_object_unref (task);
        return;
    }
    if (!ok) {
        mm_obj_warn (modem, "IMS: the SIM card does not answer on its AT channel: %s", error->message);
        give_up (ims, MM_IMS_REASON_ERROR, "sim-locked", FALSE);
        g_object_unref (task);
        return;
    }
    set_state (ims, STATE_CONNECTING);
    if (have_bearer (ims)) {
        connect_bearer (ims);
        g_object_unref (task);
        return;
    }
    properties = mm_bearer_properties_new ();
    mm_bearer_properties_set_apn (properties, IMS_APN);
    mm_bearer_properties_set_apn_type (properties, MM_BEARER_APN_TYPE_IMS);
    /* the network decides on the IP family */
    mm_iface_modem_create_bearer (MM_IFACE_MODEM (modem), properties, (GAsyncReadyCallback) create_bearer_ready, task);
}

static void
start (Ims *ims)
{
    GTask *task = g_task_new (ims->modem, NULL, NULL, NULL);

    ims->attempt++;
    g_task_set_task_data (task, GUINT_TO_POINTER (ims->attempt), NULL);
    set_state (ims, STATE_CHECKING);
    mm_ims_card_mtk_eccci_check (ims->card, (GAsyncReadyCallback) card_check_ready, task);
}

/*****************************************************************************/
/* What there is to do now */

static void
evaluate (Ims *ims)
{
    gboolean wanted;

    if (ims->wish_waits && !others_have_calls (ims)) {
        ims->wish_waits = FALSE;
        /* calls set_desired(), now or later */
        mm_iface_modem_ims_retry_desired (MM_IFACE_MODEM_IMS (ims->modem));
    }
    if (ims->calls_watch && !has_calls (ims) && !others_have_calls (ims))
        g_clear_object (&ims->calls_watch);

    wanted = ims->enabled && ims->desired && !ims->stopped;
    if (!wanted) {
        forget_failures (ims);
        if (ims->state == STATE_IDLE)
            mm_ims_channel_mtk_eccci_close (ims->channel);
        else
            take_down (ims, "disabled", TRUE);
    } else {
        g_autoptr(GError) error = NULL;

        if (!mm_ims_channel_mtk_eccci_open (ims->channel, &error))
            mm_obj_warn (ims->modem, "IMS: no channel to the service: %s", error->message);
    }

    if (ims->state != STATE_IDLE)
        return;
    if (wanted && !ims->retry_id && ims->home && mm_ims_channel_mtk_eccci_is_connected (ims->channel)) {
        if (has_calls (ims) || others_have_calls (ims))
            watch_calls (ims);
        else
            start (ims);
    }
    publish_waiting (ims);
}

static gboolean
evaluate_cb (Ims *ims)
{
    ims->evaluate_id = 0;
    evaluate (ims);
    return G_SOURCE_REMOVE;
}

static void
evaluate_soon (Ims *ims)
{
    if (!ims->evaluate_id)
        ims->evaluate_id = g_idle_add ((GSourceFunc) evaluate_cb, ims);
}

static gboolean
home_cb (Ims *ims)
{
    ims->home_id = 0;
    ims->home = TRUE;
    evaluate (ims);
    return G_SOURCE_REMOVE;
}

/* Registration or access technology have changed */
static void
network_changed (GObject *modem)
{
    g_autoptr(MmGdbusModemSkeleton)  skeleton = NULL;
    MMModem3gppRegistrationState     state = MM_MODEM_3GPP_REGISTRATION_STATE_UNKNOWN;
    Ims                             *ims = peek_ims (modem);
    gboolean                         service;

    if (!ims)
        return;
    g_object_get (modem,
                  MM_IFACE_MODEM_3GPP_REGISTRATION_STATE, &state,
                  MM_IFACE_MODEM_DBUS_SKELETON, &skeleton,
                  NULL);
    service = skeleton &&
              (mm_gdbus_modem_get_access_technologies (MM_GDBUS_MODEM (skeleton)) & MM_MODEM_ACCESS_TECHNOLOGY_LTE) &&
              mm_modem_3gpp_registration_state_is_registered (state);
    if (service && !ims->service && ims->retry_id) {
        /* do not wait for the rest of a long pause */
        clear_timer (&ims->retry_id);
        ims->retry_delay = 0;
        ims->retry_id = g_timeout_add_seconds (RETRY_NETWORK, (GSourceFunc) retry_cb, ims);
    }
    /* not begun in the network of another provider */
    if (!service || state != MM_MODEM_3GPP_REGISTRATION_STATE_HOME) {
        clear_timer (&ims->home_id);
        ims->home = FALSE;
    } else if (!ims->home && !ims->home_id)
        ims->home_id = g_timeout_add_seconds (SETTLE_HOME, (GSourceFunc) home_cb, ims);
    if (service != ims->service) {
        ims->service = service;
        /* not for another cell: that would wake the phone all the time while it moves */
        if (ims->state == STATE_RUNNING)
            send_net (ims, 0);
    }
    if (ims->enabled)
        evaluate_soon (ims);
}

/*****************************************************************************/
/* What the IMS service says */

static void
channel_connected (gpointer user_data)
{
    Ims *ims = user_data;

    ims->seen = TRUE;
    ims->version_differs = FALSE;
    if (ims->state == STATE_RUNNING) {
        /* the same generation: the service goes on with the registration it left */
        send_session (ims);
        publish_state (ims, MM_IMS_PENDING, MM_IMS_REASON_NONE);
    }
    evaluate_soon (ims);
}

static void
channel_disconnected (gpointer user_data)
{
    Ims *ims = user_data;

    calls_lost (ims);
    if (ims->state == STATE_STOPPING)
        release (ims);
    else if (ims->desired)
        publish_state (ims, MM_IMS_UNKNOWN, MM_IMS_REASON_UNKNOWN);
}

static void
channel_version_differs (gpointer user_data)
{
    Ims *ims = user_data;

    ims->version_differs = TRUE;
    take_down (ims, "disabled", TRUE);
    publish_waiting (ims);
}

static void
channel_net (guint64  id,
             gpointer user_data)
{
    Ims *ims = user_data;

    send_net (ims, id);
}

static void
channel_status (const MMImsStatus *status,
                gpointer           user_data)
{
    Ims *ims = user_data;

    if (ims->state != STATE_RUNNING)
        return;
    if (status->registration == MM_IMS_YES)
        forget_failures (ims);
    ims->voice = status->voice;
    publish (ims, status);
}

static void
channel_calls (gboolean ready,
               gpointer user_data)
{
    Ims         *ims = user_data;
    MMImsStatus  status = ims->status;

    if (ims->state != STATE_RUNNING || ready == ims->calls_ready)
        return;
    ims->calls_ready = ready;
    mm_obj_info (ims->modem, "IMS: %s", ready ? "calls can be made" : "no calls");
    if (status.registration == MM_IMS_YES) {
        status.voice = ims->voice;
        publish (ims, &status);
    }
}

static void
channel_call (const MMImsChannelMtkEccciCall *call,
              gpointer                        user_data)
{
    Ims *ims = user_data;

    if (ims->calls)
        mm_ims_calls_mtk_eccci_word (ims->calls, call);
}

static void
channel_done (guint64  id,
              gboolean ok,
              gpointer user_data)
{
    Ims *ims = user_data;

    if (ims->calls)
        mm_ims_calls_mtk_eccci_done (ims->calls, id, ok);
}

static gboolean
calls_can_dial (gpointer user_data)
{
    Ims *ims = user_data;

    return ims->desired && !ims->stopped && ims->state == STATE_RUNNING && ims->service && ims->calls_ready &&
           ims->status.registration == MM_IMS_YES && ims->status.voice == MM_IMS_YES;
}

static gboolean
calls_wanted (gpointer user_data)
{
    Ims *ims = user_data;

    return ims->desired && !ims->stopped && ims->state == STATE_RUNNING;
}

static gboolean
calls_others_busy (gpointer user_data)
{
    return others_have_calls (user_data);
}

static void
calls_needs_sound (gpointer user_data)
{
    Ims *ims = user_data;

    if (ims->state == STATE_RUNNING && !ims->voice_ebi)
        ask_dedicated (ims, 0);
}

/* The network takes the bearer down after the call, but the modem does not always say so */
static void
calls_sound_over (gpointer user_data)
{
    Ims *ims = user_data;

    if (ims->state == STATE_RUNNING && ims->voice_cid)
        voice_bearer (ims, 0, 0);
}

static const MMImsCallsMtkEccciEvents calls_events = {
    .can_dial    = calls_can_dial,
    .wanted      = calls_wanted,
    .others_busy = calls_others_busy,
    .needs_sound = calls_needs_sound,
    .sound_over  = calls_sound_over,
};

static void
channel_stopped (gpointer user_data)
{
    Ims *ims = user_data;

    if (ims->state == STATE_STOPPING)
        release (ims);
}

typedef struct {
    GObject *modem;
    guint64  id;
    guint    attempt;
} AkaContext;

static void
card_after_error_ready (MMImsCardMtkEccci *card,
                        GAsyncResult      *res,
                        GObject           *modem)
{
    g_autoptr(GError)  error = NULL;
    Ims               *ims = peek_ims (modem);

    /* the bearer is of no use without the card, and the next attempt begins with another check */
    if (!mm_ims_card_mtk_eccci_check_finish (card, res, &error) && ims && ims->state == STATE_RUNNING) {
        mm_obj_warn (modem, "IMS: the SIM card does not answer on its AT channel: %s", error->message);
        give_up (ims, MM_IMS_REASON_ERROR, "sim-locked", TRUE);
    }
    g_object_unref (modem);
}

static void
authenticate_ready (MMImsCardMtkEccci *card,
                    GAsyncResult      *res,
                    AkaContext        *ctx)
{
    Ims           *ims = peek_ims (ctx->modem);
    MMMtkEccciAka  aka;

    mm_ims_card_mtk_eccci_authenticate_finish (card, res, &aka);
    if (ims && ims->state == STATE_RUNNING && ims->attempt == ctx->attempt)
        mm_ims_channel_mtk_eccci_send_aka (ims->channel, ctx->id, &aka);
    if (ims && (aka.result == MM_MTK_ECCCI_AKA_TIMEOUT || aka.result == MM_MTK_ECCCI_AKA_ERROR))
        mm_ims_card_mtk_eccci_check (card, (GAsyncReadyCallback) card_after_error_ready, g_object_ref (ctx->modem));
    explicit_bzero (&aka, sizeof (aka));
    g_object_unref (ctx->modem);
    g_free (ctx);
}

static void
channel_aka (guint64      id,
             const gchar *app,
             const gchar *rand,
             const gchar *autn,
             gpointer     user_data)
{
    Ims        *ims = user_data;
    AkaContext *ctx;

    if (ims->state != STATE_RUNNING)
        return;
    /* the session names the USIM */
    if (!g_str_equal (app, "usim")) {
        MMMtkEccciAka aka = { .result = MM_MTK_ECCCI_AKA_NO_APP };

        mm_ims_channel_mtk_eccci_send_aka (ims->channel, id, &aka);
        return;
    }
    ctx = g_new0 (AkaContext, 1);
    ctx->modem = g_object_ref (G_OBJECT (ims->modem));
    ctx->id = id;
    ctx->attempt = ims->attempt;
    mm_ims_card_mtk_eccci_authenticate (ims->card, rand, autn, (GAsyncReadyCallback) authenticate_ready, ctx);
}

static const MMImsChannelMtkEccciEvents channel_events = {
    .connected       = channel_connected,
    .disconnected    = channel_disconnected,
    .version_differs = channel_version_differs,
    .aka             = channel_aka,
    .net             = channel_net,
    .status          = channel_status,
    .stopped         = channel_stopped,
    .calls           = channel_calls,
    .call            = channel_call,
    .done            = channel_done,
};

/*****************************************************************************/
/* IMS interface of ModemManager */

static gboolean
ims_check_support_finish (MMIfaceModemIms  *self,
                          GAsyncResult     *res,
                          gboolean         *volte,
                          gboolean         *vowifi,
                          GError          **error)
{
    *volte = g_task_propagate_boolean (G_TASK (res), NULL);
    *vowifi = FALSE;
    return TRUE;
}

static void
ims_check_support (MMIfaceModemIms     *self,
                   GAsyncReadyCallback  callback,
                   gpointer             user_data)
{
    GTask    *task = g_task_new (self, NULL, callback, user_data);
    gboolean  available = mm_ims_channel_mtk_eccci_available ();

    if (!available)
        mm_obj_info (self, "voice over LTE: the IMS service is not installed");
    else if (!peek_ims (self))
        mm_obj_info (self, "voice over LTE: no AT channel for the SIM card");
    g_task_return_boolean (task, available && peek_ims (self));
    g_object_unref (task);
}

static gboolean
ims_task_finish (MMIfaceModemIms  *self,
                 GAsyncResult     *res,
                 GError          **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
ims_set_desired (MMIfaceModemIms     *self,
                 gboolean             volte,
                 gboolean             vowifi,
                 GAsyncReadyCallback  callback,
                 gpointer             user_data)
{
    GTask *task = g_task_new (self, NULL, callback, user_data);
    Ims   *ims = peek_ims (self);

    if (!ims) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_ABORTED, "the modem is going away");
        g_object_unref (task);
        return;
    }
    /* not if there is nothing to do for it: a wish that is in force already does not wait */
    ims->wish_waits = (volte ? !ims->desired : ims->state != STATE_IDLE) && others_have_calls (ims);
    if (ims->wish_waits) {
        watch_calls (ims);
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_RETRY, "call on the other SIM");
        g_object_unref (task);
        return;
    }
    if (volte != ims->desired)
        forget_failures (ims);
    ims->desired = volte;
    evaluate (ims);
    /* off is done when the bearer is released */
    if (!volte && ims->state != STATE_IDLE) {
        ims->stop_tasks = g_list_append (ims->stop_tasks, task);
        return;
    }
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
ims_enable_unsolicited_events (MMIfaceModemIms     *self,
                               GAsyncReadyCallback  callback,
                               gpointer             user_data)
{
    GTask *task = g_task_new (self, NULL, callback, user_data);
    Ims   *ims = peek_ims (self);

    if (ims) {
        ims->enabled = TRUE;
        ims->stopped = FALSE;
        ims->seen = FALSE;
        memset (&ims->status, 0, sizeof (ims->status));
        if (!ims->watching_network) {
            g_autoptr(MmGdbusModemSkeleton) skeleton = NULL;

            ims->watching_network = TRUE;
            g_object_get (self, MM_IFACE_MODEM_DBUS_SKELETON, &skeleton, NULL);
            if (skeleton)
                g_signal_connect_object (skeleton, "notify::access-technologies", G_CALLBACK (network_changed), self,
                                         G_CONNECT_SWAPPED);
            g_signal_connect (self, "notify::" MM_IFACE_MODEM_3GPP_REGISTRATION_STATE, G_CALLBACK (network_changed), NULL);
        }
        network_changed (G_OBJECT (self));
    }
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
disable_stop_ready (MMBroadbandModemMtkEccci *modem,
                    GAsyncResult             *res,
                    GTask                    *task)
{
    Ims *ims = peek_ims (modem);

    mm_ims_mtk_eccci_stop_finish (modem, res);
    if (ims) {
        ims->enabled = FALSE;
        ims->desired = FALSE;
        /* deletes the bearer object */
        release_done (ims);
    }
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

/* The registration has ended before (mm_ims_mtk_eccci_stop()), unless enabling failed */
static void
ims_disable_unsolicited_events (MMIfaceModemIms     *self,
                                GAsyncReadyCallback  callback,
                                gpointer             user_data)
{
    mm_ims_mtk_eccci_stop (MM_BROADBAND_MODEM_MTK_ECCCI (self), (GAsyncReadyCallback) disable_stop_ready,
                           g_task_new (self, NULL, callback, user_data));
}

static gboolean
ims_load_status_finish (MMIfaceModemIms  *self,
                        GAsyncResult     *res,
                        MMImsStatus       status[MM_IMS_ACCESS_N],
                        GError          **error)
{
    Ims *ims = peek_ims (self);

    if (ims)
        status[MM_IMS_ACCESS_LTE] = ims->status;
    return g_task_propagate_boolean (G_TASK (res), error);
}

/* Known here, the modem is not asked */
static void
ims_load_status (MMIfaceModemIms     *self,
                 GAsyncReadyCallback  callback,
                 gpointer             user_data)
{
    GTask *task = g_task_new (self, NULL, callback, user_data);

    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

void
mm_ims_mtk_eccci_iface_init (MMIfaceModemImsInterface *iface)
{
    iface->check_support = ims_check_support;
    iface->check_support_finish = ims_check_support_finish;
    iface->set_desired = ims_set_desired;
    iface->set_desired_finish = ims_task_finish;
    iface->enable_unsolicited_events = ims_enable_unsolicited_events;
    iface->enable_unsolicited_events_finish = ims_task_finish;
    iface->disable_unsolicited_events = ims_disable_unsolicited_events;
    iface->disable_unsolicited_events_finish = ims_task_finish;
    iface->load_status = ims_load_status;
    iface->load_status_finish = ims_load_status_finish;
}

/*****************************************************************************/

void
mm_ims_mtk_eccci_stop_finish (MMBroadbandModemMtkEccci *modem,
                              GAsyncResult             *res)
{
    g_task_propagate_boolean (G_TASK (res), NULL);
}

void
mm_ims_mtk_eccci_stop (MMBroadbandModemMtkEccci *modem,
                       GAsyncReadyCallback       callback,
                       gpointer                  user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    Ims   *ims = peek_ims (modem);

    if (ims) {
        ims->stopped = TRUE;
        ims->wish_waits = FALSE;
        take_down (ims, "flight-mode", TRUE);
        if (ims->state != STATE_IDLE) {
            ims->stop_tasks = g_list_append (ims->stop_tasks, task);
            return;
        }
        evaluate_soon (ims);
    }
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

void
mm_ims_mtk_eccci_card_gone (MMBroadbandModemMtkEccci *modem)
{
    Ims *ims = peek_ims (modem);

    if (!ims)
        return;
    ims->stopped = TRUE;
    take_down (ims, "sim-change", FALSE);
}

static void
valid_changed (Ims *ims)
{
    if (!mm_base_modem_get_valid (MM_BASE_MODEM (ims->modem))) {
        ims->stopped = TRUE;
        take_down (ims, "modem-reset", FALSE);
    }
}

void
mm_ims_mtk_eccci_setup (MMBroadbandModemMtkEccci *modem,
                        guint                     slot,
                        MMPortSerialAt           *card)
{
    g_autoptr(GError)  error = NULL;
    Ims               *ims;

    if (g_object_get_qdata (G_OBJECT (modem), ims_quark ()))
        return;
    ims = g_new0 (Ims, 1);
    ims->modem = modem;
    g_object_set_qdata (G_OBJECT (modem), ims_quark (), ims);
    all = g_list_append (all, ims);
    if (!card)
        return;
    ims->card = mm_ims_card_mtk_eccci_new (card, &error);
    if (!ims->card) {
        mm_obj_warn (modem, "IMS: AT channel for the SIM card not opened: %s", error->message);
        return;
    }
    mm_obj_msg (modem, "AT channel for the SIM card: %s", mm_port_get_device (MM_PORT (card)));
    ims->channel = mm_ims_channel_mtk_eccci_new (slot, modem, &channel_events, ims);
    ims->calls = mm_ims_calls_mtk_eccci_new (modem, ims->channel, &calls_events, ims);
    g_signal_connect_swapped (modem, "notify::" MM_BASE_MODEM_VALID, G_CALLBACK (valid_changed), ims);
}

void
mm_ims_mtk_eccci_dispose (MMBroadbandModemMtkEccci *modem)
{
    Ims   *ims = g_object_get_qdata (G_OBJECT (modem), ims_quark ());
    GList *l;

    if (!ims)
        return;
    g_object_set_qdata (G_OBJECT (modem), ims_quark (), NULL);
    all = g_list_remove (all, ims);
    g_signal_handlers_disconnect_by_data (modem, ims);
    if (ims->channel) {
        watch_dedicated (ims, FALSE);
        /* set_valid() has ended it before; for the case that nobody called that */
        mm_ims_channel_mtk_eccci_send_stop (ims->channel, "modem-reset", FALSE, 0);
        /* no events from here on */
        ims->state = STATE_IDLE;
        ims->desired = FALSE;
        mm_ims_channel_mtk_eccci_end_generation (ims->channel);
        g_clear_pointer (&ims->calls, mm_ims_calls_mtk_eccci_free);
        mm_ims_channel_mtk_eccci_free (ims->channel);
    }
    clear_netdev (ims);
    clear_timer (&ims->timer);
    clear_timer (&ims->retry_id);
    clear_timer (&ims->evaluate_id);
    clear_timer (&ims->home_id);
    return_stop_tasks (ims);
    g_clear_object (&ims->calls_watch);
    g_clear_object (&ims->bearer);
    g_clear_object (&ims->card);
    g_free (ims);
    /* its call may have been what another one waits for */
    for (l = all; l; l = g_list_next (l))
        if (((Ims *) l->data)->channel)
            evaluate_soon (l->data);
}
