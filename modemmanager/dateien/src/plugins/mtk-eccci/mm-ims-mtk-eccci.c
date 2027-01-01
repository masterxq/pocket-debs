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
 * up to RETRY_MAX; the timer does not wake the phone. A bearer the network has
 * taken away is set up again after RETRY_LOST, once in LOST_AGAIN. If the service goes
 * away the bearer stays, and it gets the same session when it is back.
 *
 * Wi-Fi calling: mm-ims-access.c decides whether the registration is to be on
 * LTE or on WLAN, and has the tunnel. A registration over WLAN is a generation
 * like the others, without a bearer of the modem ("over_wlan"); the states above are
 * those of the way over LTE only. There is one generation at any time:
 *
 *   to WLAN   the tunnel is up. The generation on LTE ends, the modem is told
 *             that WLAN is in front, and a new one begins. The bearer is kept
 *             until that is registered (KEPT); some networks end it themselves
 *   to LTE    CHECKING to ADDRESS while the one over WLAN goes on, then a new
 *             generation, and only then the tunnel is not needed any more
 *
 * It goes on while the modem is disabled and its radio off.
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
#include "mm-ims-access.h"
#include "mm-ims-calls-mtk-eccci.h"
#include "mm-ims-card-mtk-eccci.h"
#include "mm-ims-channel-mtk-eccci.h"
#include "mm-ims-mtk-eccci.h"
#include "mm-ims-netdev-mtk-eccci.h"
#include "mm-ims-wlan-mtk-eccci.h"
#include "mm-log-object.h"
#include "mm-modem-helpers.h"

#define IMS_APN          "ims"
#define ADDRESS_TIMEOUT  30   /* seconds */
#define STOP_LIMIT       3000 /* ms, with a network to deregister from */
#define STOP_LIMIT_SHORT 1000
#define RETRY_FIRST      30   /* seconds */
#define RETRY_MAX        1920
#define RETRY_NETWORK    5    /* the network is back */
#define RETRY_LOST       2    /* the bearer is gone, but not the network */
#define RETRY_COMING     5    /* the same, and a tunnel is being set up */
#define LOST_AGAIN       300
#define SETTLE_HOME      1    /* registration and access technology are reported one after the other */
#define MAX_PCSCF        8
#define MAX_EMERGENCY    16

typedef enum {
    STATE_IDLE,
    STATE_CHECKING,
    STATE_CONNECTING,
    STATE_ADDRESS,
    STATE_RUNNING,
    STATE_KEPT,     /* the bearer is there, and the registration on its way to WLAN */
    STATE_STOPPING,
    STATE_RELEASING
} State;

static const gchar *state_names[] = {
    "idle", "checking the SIM card", "connecting", "waiting for an address", "running", "bearer kept", "stopping", "releasing"
};

/* The registration over WLAN */
typedef enum {
    WLAN_NONE,
    WLAN_PREPARING, /* the modem is being told */
    WLAN_RUNNING,
    WLAN_STOPPING
} WlanState;

/* A challenge for the SIM card, of the registration or of the tunnel */
typedef struct {
    GObject  *modem;
    gboolean  tunnel;
    guint64   id;
    guint     session;
    gchar     rand[33];
    gchar     autn[33];
} Challenge;

typedef struct {
    MMBroadbandModemMtkEccci *modem; /* not a reference */
    /* both or none: without them there is no IMS, only the calls of this SIM count for the other one */
    MMImsCardMtkEccci        *card;
    MMImsChannelMtkEccci     *channel;
    MMImsCallsMtkEccci       *calls;

    gboolean                  enabled;
    gboolean                  desired; /* voice over LTE */
    gboolean                  stopped; /* until the modem is enabled again */
    gboolean                  vowifi_desired;
    gboolean                  wlan_stopped; /* the same, if Wi-Fi calling does not go on without the radio */
    gboolean                  watching_network;
    gboolean                  service; /* registered on LTE */
    gboolean                  home;    /* the same at the own provider, for SETTLE_HOME */
    guint                     home_id;
    gboolean                  seen;    /* the IMS service was connected since the modem was enabled */
    gboolean                  version_differs;

    State                     state;
    guint                     attempt; /* counts them, results of an earlier one are dropped */
    guint                     session; /* counts the generations */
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

    gint64                    lost_at;

    /* Wi-Fi calling, NULL: the modem object has no IMS */
    MMImsAccessControl       *control;
    MMImsWlanMtkEccci        *wlan;
    gboolean                  control_on;
    MMImsAccess               target;      /* where the registration is to be */
    WlanState                 wlan_state;
    guint                     wlan_timer;
    gchar                    *tunnel_dev;  /* NULL: there is none */
    gchar                    *tunnel_address;
    gchar                    *tunnel_pcscf;
    gboolean                  tunnel_carries;
    MMImsStatus               wlan_status;
    MMPortSerial             *ports[2];    /* held open, ModemManager closes them when it disables the modem */
    gboolean                  registered;  /* in a network, for calls */
    gboolean                  roaming;
    gint                      rsrp;
    gboolean                  rsrp_asked;
    Challenge                *asked;       /* the card has it */
    Challenge                *waiting;     /* of the other one of the two */

    GObject                  *calls_watch; /* owner of the signal handlers, while something waits for the end of a call */
    guint                     calls_watched; /* number of modem objects */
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
static void end_wlan      (Ims *ims, const gchar *reason, gboolean carries);
static void watch_dedicated (Ims *ims, gboolean on);

/* The generation is one over the tunnel */
static gboolean
over_wlan (Ims *ims)
{
    return ims->wlan_state == WLAN_RUNNING || ims->wlan_state == WLAN_STOPPING;
}

/* There is a generation, and it is to go on */
static gboolean
runs (Ims *ims)
{
    return ims->state == STATE_RUNNING || ims->wlan_state == WLAN_RUNNING;
}

static gboolean
vowifi_wanted (Ims *ims)
{
    return ims->vowifi_desired && !ims->wlan_stopped;
}

/* It can be begun, or goes on */
static gboolean
volte_wanted (Ims *ims)
{
    return ims->enabled && ims->desired && !ims->stopped;
}

/*****************************************************************************/
/* Status for the clients */

static void
publish_wlan (Ims               *ims,
              const MMImsStatus *status)
{
    MMImsStatus now = *status;

    if (now.voice == MM_IMS_YES && !ims->calls_ready)
        now.voice = MM_IMS_NO;
    ims->wlan_status = now;
    mm_ims_access_control_status (ims->control, &now);
}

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
    if (!ims->desired || ims->target == MM_IMS_ACCESS_WLAN || ims->wlan_state != WLAN_NONE)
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

    if (ims->calls_watch && ims->calls_watched == g_list_length (all))
        return;
    g_clear_object (&ims->calls_watch);
    ims->calls_watched = g_list_length (all);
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

/* What is not wanted is gone, and the modem has the settings for it */
static gboolean
is_down (Ims *ims)
{
    return (volte_wanted (ims) || ims->state == STATE_IDLE) &&
           (vowifi_wanted (ims) ||
            (ims->wlan_state == WLAN_NONE && (!ims->wlan || mm_ims_wlan_mtk_eccci_is (ims->wlan, MM_IMS_WLAN_MTK_ECCCI_OFF))));
}

static void
return_stop_tasks (Ims *ims)
{
    GList *tasks;
    GList *l;

    if (!is_down (ims))
        return;
    tasks = g_steal_pointer (&ims->stop_tasks);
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
    if (!over_wlan (ims)) {
        mm_ims_channel_mtk_eccci_end_generation (ims->channel);
        calls_lost (ims);
    }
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
    case STATE_KEPT:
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

/* The registration goes to WLAN, without a word to the network: the one there takes the place of this one. */
static void
keep_bearer (Ims *ims)
{
    mm_obj_info (ims->modem, "IMS: ending the registration, the bearer is kept");
    ims->attempt++;
    watch_dedicated (ims, FALSE);
    mm_ims_channel_mtk_eccci_send_stop (ims->channel, "bearer-lost", FALSE, 0);
    mm_ims_channel_mtk_eccci_end_generation (ims->channel);
    calls_lost (ims);
    clear_netdev (ims);
    set_state (ims, STATE_KEPT);
    publish_waiting (ims);
}

/* This attempt has failed, or what it had is gone */
static void
give_up (Ims         *ims,
         MMImsReason  reason,
         const gchar *stop_reason,
         gboolean     carries)
{
    gboolean leaving = ims->wlan_state == WLAN_RUNNING && ims->target == MM_IMS_ACCESS_LTE;

    retry_later (ims, reason);
    /* with a WLAN there the registration can be on that meanwhile */
    if (ims->control_on && reason != MM_IMS_REASON_NO_NETWORK &&
        mm_ims_access_control_failed (ims->control, MM_IMS_ACCESS_LTE)) {
        mm_obj_info (ims->modem, "IMS: the registration stays on WLAN");
        ims->target = MM_IMS_ACCESS_WLAN;
    } else if (leaving)
        end_wlan (ims, "disabled", TRUE);
    take_down (ims, stop_reason, carries);
    publish_waiting (ims);
}

/* The network has taken the bearer away. Some do that when the card registers over WLAN: back at once, but not again and
 * again. */
static void
bearer_lost (Ims *ims)
{
    gint64 now = g_get_monotonic_time ();

    if (!ims->service || (ims->lost_at && now - ims->lost_at < LOST_AGAIN * G_USEC_PER_SEC)) {
        give_up (ims, MM_IMS_REASON_NO_NETWORK, "bearer-lost", FALSE);
        return;
    }
    ims->lost_at = now;
    forget_failures (ims);
    ims->failed = MM_IMS_REASON_NO_NETWORK;
    ims->retry_id = g_timeout_add_seconds ((ims->control_on && mm_ims_access_control_is_coming (ims->control)) ? RETRY_COMING : RETRY_LOST,
                                           (GSourceFunc) retry_cb, ims);
    take_down (ims, "bearer-lost", FALSE);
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

/* As the registration reports of the modem said it last: nothing is asked for it, and nothing sent when it changes */
static void
serving_cell (Ims                      *ims,
              MMImsChannelMtkEccciCell *cell)
{
    g_autoptr(MmGdbusModem3gppSkeleton) skeleton = NULL;

    if (!ims->service || !mm_iface_modem_3gpp_get_lte_cell (MM_IFACE_MODEM_3GPP (ims->modem), &cell->tac, &cell->cell))
        return;
    g_object_get (ims->modem, MM_IFACE_MODEM_3GPP_DBUS_SKELETON, &skeleton, NULL);
    /* the network it is in, not the one of the card */
    if (skeleton && all_digits (mm_gdbus_modem3gpp_get_operator_code (MM_GDBUS_MODEM3GPP (skeleton)), 5, 6))
        cell->plmn = g_strdup (mm_gdbus_modem3gpp_get_operator_code (MM_GDBUS_MODEM3GPP (skeleton)));
}

static void
send_net (Ims     *ims,
          guint64  id)
{
    MMImsChannelMtkEccciCell cell = { 0 };
    guint                    ebi;

    pdn_of (ims, &ebi);
    if (over_wlan (ims))
        mm_ims_channel_mtk_eccci_send_net (ims->channel, id, ims->tunnel_carries, 0, 0, NULL);
    else {
        serving_cell (ims, &cell);
        mm_ims_channel_mtk_eccci_send_net (ims->channel, id, ims->service, ebi, ims->voice_ebi, &cell);
        g_free (cell.plmn);
    }
}

typedef struct {
    gchar *imsi;
    gchar *mcc;
    gchar *mnc;
    gchar *imei; /* NULL: not known */
} Identity;

static void
identity_clear (Identity *identity)
{
    g_free (identity->imsi);
    g_free (identity->mcc);
    g_free (identity->mnc);
    g_free (identity->imei);
}

G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC (Identity, identity_clear)

/* FALSE: the identity of the card is not known */
static gboolean
load_identity (Ims       *ims,
               MMBaseSim *sim,
               Identity  *identity)
{
    g_autoptr(MmGdbusModem3gppSkeleton) skeleton = NULL;
    const gchar                        *operator;
    const gchar                        *imsi;

    if (!sim)
        return FALSE;
    /* the length of the MNC is on the card (EF_AD) */
    operator = mm_gdbus_sim_get_operator_identifier (MM_GDBUS_SIM (sim));
    imsi = mm_gdbus_sim_get_imsi (MM_GDBUS_SIM (sim));
    if (!all_digits (operator, 5, 6) || !all_digits (imsi, 6, 15) || !g_str_has_prefix (imsi, operator))
        return FALSE;
    identity->imsi = g_strdup (imsi);
    identity->mcc = g_strndup (operator, 3);
    identity->mnc = g_strdup (operator + 3);
    g_object_get (ims->modem, MM_IFACE_MODEM_3GPP_DBUS_SKELETON, &skeleton, NULL);
    if (skeleton && all_digits (mm_gdbus_modem3gpp_get_imei (MM_GDBUS_MODEM3GPP (skeleton)), 15, 15))
        identity->imei = g_strdup (mm_gdbus_modem3gpp_get_imei (MM_GDBUS_MODEM3GPP (skeleton)));
    else {
        g_autoptr(MmGdbusModemSkeleton) general = NULL;

        g_object_get (ims->modem, MM_IFACE_MODEM_DBUS_SKELETON, &general, NULL);
        if (general && all_digits (mm_gdbus_modem_get_equipment_identifier (MM_GDBUS_MODEM (general)), 15, 15))
            identity->imei = g_strdup (mm_gdbus_modem_get_equipment_identifier (MM_GDBUS_MODEM (general)));
    }
    return TRUE;
}

static gboolean
send_session (Ims *ims)
{
    g_autoptr(MMBaseSim)         sim = NULL;
    g_auto(Identity)             identity = { 0 };
    g_autofree gchar            *emergency = NULL;
    MMImsChannelMtkEccciSession  session = { 0 };
    MMImsChannelMtkEccciCell     cell = { 0 };

    g_object_get (ims->modem, MM_IFACE_MODEM_SIM, &sim, NULL);
    if (!load_identity (ims, sim, &identity))
        return FALSE;
    session.imsi = identity.imsi;
    session.mcc = identity.mcc;
    session.mnc = identity.mnc;
    session.imei = identity.imei;
    emergency = emergency_numbers (sim);
    session.emergency = emergency;
    if (over_wlan (ims)) {
        session.dev = ims->tunnel_dev;
        session.address = ims->tunnel_address;
        session.pcscf = ims->tunnel_pcscf;
        mm_ims_channel_mtk_eccci_send_session (ims->channel, &session, ims->tunnel_carries);
        return TRUE;
    }
    session.dev = ims->dev;
    session.address = ims->address;
    session.pcscf = ims->pcscf;
    pdn_of (ims, &session.ebi);
    serving_cell (ims, &cell);
    session.cell = &cell;
    mm_ims_channel_mtk_eccci_send_session (ims->channel, &session, ims->service);
    g_free (cell.plmn);
    if (ims->voice_ebi)
        send_net (ims, 0);
    return TRUE;
}

static void
begin_session (Ims *ims)
{
    gboolean from_wlan = over_wlan (ims);

    set_state (ims, STATE_RUNNING);
    ims->attempt++;
    ims->session++;
    if (from_wlan) {
        clear_timer (&ims->wlan_timer);
        ims->wlan_state = WLAN_NONE;
    }
    watch_dedicated (ims, TRUE);
    mm_ims_channel_mtk_eccci_begin_generation (ims->channel);
    calls_lost (ims);
    if (ims->control_on) {
        mm_ims_access_control_moved (ims->control, MM_IMS_ACCESS_LTE);
        mm_ims_wlan_mtk_eccci_set (ims->wlan, MM_IMS_WLAN_MTK_ECCCI_ALLOWED);
    }
    if (!send_session (ims)) {
        mm_obj_warn (ims->modem, "IMS: no usable identity on the SIM card");
        give_up (ims, MM_IMS_REASON_ERROR, "bearer-lost", FALSE);
        return;
    }
    mm_obj_info (ims->modem, "IMS: the service can register on %s", ims->dev);
    publish_state (ims, MM_IMS_PENDING, MM_IMS_REASON_NONE);
}

/*****************************************************************************/
/* Registration over WLAN */

static void
begin_wlan_session (Ims *ims)
{
    static const MMImsStatus pending = { .registration = MM_IMS_PENDING, .voice = MM_IMS_NO, .reason = MM_IMS_REASON_NONE };

    ims->wlan_state = WLAN_RUNNING;
    ims->session++;
    mm_ims_channel_mtk_eccci_begin_generation (ims->channel);
    calls_lost (ims);
    if (!send_session (ims)) {
        mm_obj_warn (ims->modem, "IMS: no usable identity on the SIM card");
        end_wlan (ims, "bearer-lost", FALSE);
        return;
    }
    mm_obj_info (ims->modem, "IMS: the service can register over WLAN, on %s", ims->tunnel_dev);
    publish_wlan (ims, &pending);
}

static void
wlan_ended (Ims *ims)
{
    clear_timer (&ims->wlan_timer);
    ims->wlan_state = WLAN_NONE;
    ims->session++;
    if (ims->state != STATE_RUNNING) {
        mm_ims_channel_mtk_eccci_end_generation (ims->channel);
        calls_lost (ims);
    }
    memset (&ims->wlan_status, 0, sizeof (ims->wlan_status));
    /* before the tunnel goes: the modem must not count on it */
    mm_ims_wlan_mtk_eccci_set (ims->wlan, vowifi_wanted (ims) ? MM_IMS_WLAN_MTK_ECCCI_ALLOWED : MM_IMS_WLAN_MTK_ECCCI_OFF);
    if (ims->control_on && ims->target == MM_IMS_ACCESS_LTE)
        mm_ims_access_control_moved (ims->control, MM_IMS_ACCESS_LTE);
    return_stop_tasks (ims);
    evaluate_soon (ims);
}

static gboolean
wlan_stop_limit_cb (Ims *ims)
{
    ims->wlan_timer = 0;
    mm_obj_warn (ims->modem, "IMS: the service did not end the registration in time");
    wlan_ended (ims);
    return G_SOURCE_REMOVE;
}

/* carries: the tunnel and the card are still there */
static void
end_wlan (Ims         *ims,
          const gchar *reason,
          gboolean     carries)
{
    switch (ims->wlan_state) {
    case WLAN_PREPARING:
        wlan_ended (ims);
        break;
    case WLAN_STOPPING:
        if (!carries)
            wlan_ended (ims);
        break;
    case WLAN_RUNNING:
        mm_obj_info (ims->modem, "IMS: ending the registration over WLAN (%s)", reason);
        carries = carries && ims->tunnel_carries;
        mm_ims_channel_mtk_eccci_send_stop (ims->channel, reason, carries, carries ? STOP_LIMIT : 0);
        if (!carries || !mm_ims_channel_mtk_eccci_is_connected (ims->channel)) {
            wlan_ended (ims);
            break;
        }
        ims->wlan_state = WLAN_STOPPING;
        ims->wlan_timer = g_timeout_add (STOP_LIMIT, (GSourceFunc) wlan_stop_limit_cb, ims);
        break;
    case WLAN_NONE:
    default:
        break;
    }
}

/* The modem has taken the settings */
static void
modem_told (gpointer user_data)
{
    Ims *ims = user_data;

    return_stop_tasks (ims);
    evaluate_soon (ims);
}

static void
control_move (MMImsAccess        access,
              const MMImsTunnel *tunnel,
              gboolean           gone,
              gpointer           user_data)
{
    Ims *ims = user_data;

    ims->target = access;
    forget_failures (ims);
    if (tunnel) {
        g_free (ims->tunnel_dev);
        g_free (ims->tunnel_address);
        g_free (ims->tunnel_pcscf);
        ims->tunnel_dev = g_strdup (tunnel->dev);
        ims->tunnel_address = g_strdup (tunnel->address);
        ims->tunnel_pcscf = g_strdup (tunnel->pcscf);
        ims->tunnel_carries = TRUE;
        /* another tunnel is another generation, without a stop before it */
        if (ims->wlan_state == WLAN_RUNNING)
            begin_wlan_session (ims);
    } else if (gone) {
        ims->tunnel_carries = FALSE;
        end_wlan (ims, "bearer-lost", FALSE);
    }
    evaluate_soon (ims);
}

static void
control_carries (gboolean carries,
                 gpointer user_data)
{
    Ims *ims = user_data;

    ims->tunnel_carries = carries;
    if (ims->wlan_state == WLAN_RUNNING)
        send_net (ims, 0);
}

static void
cesq_ready (MMBaseModem  *modem,
            GAsyncResult *res)
{
    Ims         *ims = peek_ims (modem);
    const gchar *response = mm_base_modem_at_command_full_finish (modem, res, NULL);
    guint        rxlev, ber, rscp, ecn0, rsrq, rsrp;

    if (!ims)
        return;
    ims->rsrp_asked = FALSE;
    /* 3GPP TS 27.007: 1 is -140 dBm */
    if (response && mm_3gpp_parse_cesq_response (response, &rxlev, &ber, &rscp, &ecn0, &rsrq, &rsrp, NULL))
        ims->rsrp = (rsrp <= 97) ? (gint) rsrp - 141 : 0;
    evaluate_soon (ims);
}

static void
control_measure (gpointer user_data)
{
    Ims            *ims = user_data;
    MMPortSerialAt *port = mm_base_modem_peek_port_secondary (MM_BASE_MODEM (ims->modem));

    if (ims->rsrp_asked || !port || !ims->enabled)
        return;
    ims->rsrp_asked = TRUE;
    mm_base_modem_at_command_full (MM_BASE_MODEM (ims->modem), MM_IFACE_PORT_AT (port), "+CESQ", 3, FALSE, FALSE, NULL,
                                   (GAsyncReadyCallback) cesq_ready, NULL);
}

/* For calls while the modem is disabled */
static void
hold_ports (Ims      *ims,
            gboolean  hold)
{
    guint i;

    if (hold == !!ims->ports[0])
        return;
    if (hold) {
        MMPortSerialAt *ports[2] = {
            mm_base_modem_peek_port_primary (MM_BASE_MODEM (ims->modem)),
            mm_base_modem_peek_port_secondary (MM_BASE_MODEM (ims->modem)),
        };

        for (i = 0; i < G_N_ELEMENTS (ports); i++)
            if (ports[i] && mm_port_serial_open (MM_PORT_SERIAL (ports[i]), NULL))
                ims->ports[i] = g_object_ref (MM_PORT_SERIAL (ports[i]));
        return;
    }
    for (i = 0; i < G_N_ELEMENTS (ims->ports); i++) {
        if (ims->ports[i])
            mm_port_serial_close (ims->ports[i]);
        g_clear_object (&ims->ports[i]);
    }
}

static void
evaluate_wlan (Ims *ims)
{
    gboolean wanted = vowifi_wanted (ims);

    hold_ports (ims, ims->control_on && ims->stopped);
    if (wanted && !ims->control_on) {
        g_autoptr(MMBaseSim) sim = NULL;
        g_auto(Identity)     identity = { 0 };

        g_object_get (ims->modem, MM_IFACE_MODEM_SIM, &sim, NULL);
        if (load_identity (ims, sim, &identity)) {
            ims->control_on = TRUE;
            ims->target = MM_IMS_ACCESS_LTE;
            mm_ims_access_control_start (ims->control, identity.imsi, identity.mcc, identity.mnc, identity.imei);
            if (ims->wlan_state == WLAN_NONE)
                mm_ims_wlan_mtk_eccci_set (ims->wlan, MM_IMS_WLAN_MTK_ECCCI_ALLOWED);
        }
    }
    if (ims->control_on) {
        MMImsCell cell = MM_IMS_CELL_NONE;

        if (ims->enabled && !ims->stopped && ims->registered)
            cell = (ims->home && ims->desired) ? MM_IMS_CELL_IMS : MM_IMS_CELL_VOICE;
        mm_ims_access_control_set_cell (ims->control, cell, ims->roaming, cell == MM_IMS_CELL_IMS ? ims->rsrp : 0);
        mm_ims_access_control_set_busy (ims->control, has_calls (ims) || others_have_calls (ims));
        watch_calls (ims);
    }
    if (!wanted) {
        ims->target = MM_IMS_ACCESS_LTE;
        end_wlan (ims, "disabled", TRUE);
        if (ims->control_on && ims->wlan_state == WLAN_NONE) {
            ims->control_on = FALSE;
            if (ims->wlan)
                mm_ims_wlan_mtk_eccci_set (ims->wlan, MM_IMS_WLAN_MTK_ECCCI_OFF);
            mm_ims_access_control_stop (ims->control);
        }
    } else if (ims->target == MM_IMS_ACCESS_LTE) {
        if (ims->wlan_state == WLAN_PREPARING)
            end_wlan (ims, "disabled", TRUE);
        else if (ims->wlan_state == WLAN_RUNNING) {
            if (volte_wanted (ims) && ims->home)
                /* the modem would set the bearer up over WLAN */
                mm_ims_wlan_mtk_eccci_set (ims->wlan, MM_IMS_WLAN_MTK_ECCCI_BEHIND);
            else
                end_wlan (ims, "disabled", TRUE);
        }
    } else if ((ims->state == STATE_IDLE || ims->state == STATE_KEPT) && mm_ims_channel_mtk_eccci_is_connected (ims->channel) && ims->tunnel_carries) {
        if (ims->wlan_state == WLAN_NONE && !has_calls (ims) && !others_have_calls (ims))
            ims->wlan_state = WLAN_PREPARING;
        if (ims->wlan_state == WLAN_PREPARING && !has_calls (ims) && !others_have_calls (ims) &&
            mm_ims_wlan_mtk_eccci_set (ims->wlan, MM_IMS_WLAN_MTK_ECCCI_FRONT))
            begin_wlan_session (ims);
        else if (ims->wlan_state == WLAN_RUNNING)
            /* it was to go to LTE, but stays */
            mm_ims_wlan_mtk_eccci_set (ims->wlan, MM_IMS_WLAN_MTK_ECCCI_FRONT);
    }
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
    if (ims->state == STATE_STOPPING || ims->state == STATE_KEPT)
        take_down (ims, "bearer-lost", FALSE);
    else if (ims->state == STATE_ADDRESS || ims->state == STATE_RUNNING) {
        mm_obj_info (ims->modem, "IMS: the bearer is gone");
        bearer_lost (ims);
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
    if (ims->calls_watch && !has_calls (ims) && !others_have_calls (ims) && !ims->control_on)
        g_clear_object (&ims->calls_watch);

    if (volte_wanted (ims) || vowifi_wanted (ims)) {
        g_autoptr(GError) error = NULL;

        if (!mm_ims_channel_mtk_eccci_open (ims->channel, &error))
            mm_obj_warn (ims->modem, "IMS: no channel to the service: %s", error->message);
    }
    evaluate_wlan (ims);
    wanted = volte_wanted (ims) && ims->target == MM_IMS_ACCESS_LTE;
    if (!wanted) {
        forget_failures (ims);
        if (ims->target == MM_IMS_ACCESS_WLAN && volte_wanted (ims)) {
            if (ims->state == STATE_RUNNING) {
                keep_bearer (ims);
                evaluate_soon (ims);
            } else if (ims->state != STATE_KEPT ||
                       (ims->wlan_state == WLAN_RUNNING && ims->wlan_status.registration == MM_IMS_YES &&
                        !has_calls (ims) && !others_have_calls (ims)))
                take_down (ims, "bearer-lost", FALSE);
        } else
            take_down (ims, "disabled", TRUE);
        if (ims->state == STATE_IDLE && ims->wlan_state == WLAN_NONE && !vowifi_wanted (ims) && !volte_wanted (ims))
            mm_ims_channel_mtk_eccci_close (ims->channel);
    }

    /* back to LTE: a new one, the network can have given up this one without a word */
    if (wanted && ims->state == STATE_KEPT)
        take_down (ims, "bearer-lost", FALSE);

    return_stop_tasks (ims);
    if (ims->state != STATE_IDLE)
        return;
    if (wanted && !ims->retry_id && ims->home && mm_ims_channel_mtk_eccci_is_connected (ims->channel) &&
        (ims->wlan_state == WLAN_NONE || ims->wlan_state == WLAN_RUNNING)) {
        if (has_calls (ims) || others_have_calls (ims))
            watch_calls (ims);
        else if (mm_ims_wlan_mtk_eccci_is (ims->wlan, MM_IMS_WLAN_MTK_ECCCI_OFF) ||
                 mm_ims_wlan_mtk_eccci_is (ims->wlan, MM_IMS_WLAN_MTK_ECCCI_ALLOWED) ||
                 mm_ims_wlan_mtk_eccci_is (ims->wlan, MM_IMS_WLAN_MTK_ECCCI_BEHIND))
            /* else modem_told() comes back here */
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
    ims->registered = mm_modem_3gpp_registration_state_is_registered (state);
    ims->roaming = state == MM_MODEM_3GPP_REGISTRATION_STATE_ROAMING;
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
    if (runs (ims)) {
        /* the same generation: the service goes on with the registration it left */
        send_session (ims);
        if (ims->state == STATE_RUNNING)
            publish_state (ims, MM_IMS_PENDING, MM_IMS_REASON_NONE);
        else {
            ims->wlan_status.registration = MM_IMS_PENDING;
            publish_wlan (ims, &ims->wlan_status);
        }
    }
    evaluate_soon (ims);
}

static void
channel_disconnected (gpointer user_data)
{
    Ims *ims = user_data;

    calls_lost (ims);
    if (ims->wlan_state == WLAN_STOPPING)
        wlan_ended (ims);
    else if (ims->wlan_state == WLAN_RUNNING) {
        static const MMImsStatus unknown = { 0 };

        publish_wlan (ims, &unknown);
    }
    if (ims->state == STATE_STOPPING)
        release (ims);
    else if (ims->desired && !over_wlan (ims))
        publish_state (ims, MM_IMS_UNKNOWN, MM_IMS_REASON_UNKNOWN);
}

static void
channel_version_differs (gpointer user_data)
{
    Ims *ims = user_data;

    ims->version_differs = TRUE;
    end_wlan (ims, "disabled", FALSE);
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

    if (!runs (ims))
        return;
    ims->voice = status->voice;
    if (over_wlan (ims)) {
        publish_wlan (ims, status);
        if (ims->state == STATE_KEPT)
            evaluate_soon (ims);
        return;
    }
    if (status->registration == MM_IMS_YES)
        forget_failures (ims);
    publish (ims, status);
}

static void
channel_calls (gboolean ready,
               gpointer user_data)
{
    Ims         *ims = user_data;
    MMImsStatus  status = over_wlan (ims) ? ims->wlan_status : ims->status;

    if (!runs (ims) || ready == ims->calls_ready)
        return;
    ims->calls_ready = ready;
    mm_obj_info (ims->modem, "IMS: %s", ready ? "calls can be made" : "no calls");
    if (status.registration == MM_IMS_YES) {
        status.voice = ims->voice;
        if (over_wlan (ims))
            publish_wlan (ims, &status);
        else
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
    /* it can be circuit switched now, in the same state */
    if (g_str_equal (call->state, "moved"))
        mm_iface_modem_ims_call_access_changed (MM_IFACE_MODEM_IMS (ims->modem));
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

    if (over_wlan (ims))
        return vowifi_wanted (ims) && ims->wlan_state == WLAN_RUNNING && ims->tunnel_carries && ims->calls_ready &&
               ims->wlan_status.registration == MM_IMS_YES && ims->wlan_status.voice == MM_IMS_YES;
    return ims->desired && !ims->stopped && ims->state == STATE_RUNNING && ims->service && ims->calls_ready &&
           ims->status.registration == MM_IMS_YES && ims->status.voice == MM_IMS_YES;
}

static gboolean
calls_wanted (gpointer user_data)
{
    Ims *ims = user_data;

    if (over_wlan (ims))
        return vowifi_wanted (ims) && ims->wlan_state == WLAN_RUNNING;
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

    if (ims->wlan_state == WLAN_STOPPING)
        wlan_ended (ims);
    if (ims->state == STATE_STOPPING)
        release (ims);
}

/* The card has one at a time. The second one of the same side is refused, one of the other side waits. */

static const gchar *
aka_result_string (MMMtkEccciAkaResult result)
{
    switch (result) {
    case MM_MTK_ECCCI_AKA_OK:
        return "ok";
    case MM_MTK_ECCCI_AKA_SYNC:
        return "sync";
    case MM_MTK_ECCCI_AKA_MAC:
        return "mac";
    case MM_MTK_ECCCI_AKA_REFUSED:
        return "refused";
    case MM_MTK_ECCCI_AKA_NO_APP:
        return "no-app";
    case MM_MTK_ECCCI_AKA_LOCKED:
        return "locked";
    case MM_MTK_ECCCI_AKA_BUSY:
        return "busy";
    case MM_MTK_ECCCI_AKA_TIMEOUT:
        return "timeout";
    case MM_MTK_ECCCI_AKA_ERROR:
    default:
        return "error";
    }
}

static void
answer_challenge (Ims                 *ims,
                  const Challenge     *challenge,
                  const MMMtkEccciAka *aka)
{
    if (challenge->tunnel) {
        if (ims->control_on)
            mm_ims_access_control_answer (ims->control, challenge->id, aka_result_string (aka->result),
                                          aka->res, aka->ck, aka->ik, aka->auts);
    } else if (runs (ims) && ims->session == challenge->session)
        mm_ims_channel_mtk_eccci_send_aka (ims->channel, challenge->id, aka);
}

static void
challenge_free (Challenge *challenge)
{
    g_object_unref (challenge->modem);
    explicit_bzero (challenge, sizeof (*challenge));
    g_free (challenge);
}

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

static void ask_card (Ims *ims, Challenge *challenge);

static void
authenticate_ready (MMImsCardMtkEccci *card,
                    GAsyncResult      *res,
                    Challenge         *challenge)
{
    Ims           *ims = peek_ims (challenge->modem);
    MMMtkEccciAka  aka;

    mm_ims_card_mtk_eccci_authenticate_finish (card, res, &aka);
    if (ims) {
        ims->asked = NULL;
        answer_challenge (ims, challenge, &aka);
        if (aka.result == MM_MTK_ECCCI_AKA_TIMEOUT || aka.result == MM_MTK_ECCCI_AKA_ERROR)
            mm_ims_card_mtk_eccci_check (card, (GAsyncReadyCallback) card_after_error_ready,
                                         g_object_ref (challenge->modem));
        if (ims->waiting && !ims->asked)
            ask_card (ims, g_steal_pointer (&ims->waiting));
    }
    explicit_bzero (&aka, sizeof (aka));
    challenge_free (challenge);
}

static void
ask_card (Ims       *ims,
          Challenge *challenge)
{
    ims->asked = challenge;
    mm_ims_card_mtk_eccci_authenticate (ims->card, challenge->rand, challenge->autn,
                                        (GAsyncReadyCallback) authenticate_ready, challenge);
}

/* rand, autn: 32 hex digits each, that has been checked */
static void
take_challenge (Ims         *ims,
                gboolean     tunnel,
                guint64      id,
                const gchar *rand,
                const gchar *autn)
{
    Challenge *challenge = g_new0 (Challenge, 1);

    challenge->modem = g_object_ref (G_OBJECT (ims->modem));
    challenge->tunnel = tunnel;
    challenge->id = id;
    challenge->session = ims->session;
    g_strlcpy (challenge->rand, rand, sizeof (challenge->rand));
    g_strlcpy (challenge->autn, autn, sizeof (challenge->autn));
    if (!ims->asked)
        ask_card (ims, challenge);
    else if (ims->asked->tunnel != tunnel) {
        /* the one before is of no interest any more */
        g_clear_pointer (&ims->waiting, challenge_free);
        ims->waiting = challenge;
    } else {
        MMMtkEccciAka aka = { .result = MM_MTK_ECCCI_AKA_BUSY };

        answer_challenge (ims, challenge, &aka);
        challenge_free (challenge);
    }
}

static void
channel_aka (guint64      id,
             const gchar *app,
             const gchar *rand,
             const gchar *autn,
             gpointer     user_data)
{
    Ims *ims = user_data;

    if (!runs (ims))
        return;
    /* the session names the USIM */
    if (!g_str_equal (app, "usim")) {
        MMMtkEccciAka aka = { .result = MM_MTK_ECCCI_AKA_NO_APP };

        mm_ims_channel_mtk_eccci_send_aka (ims->channel, id, &aka);
        return;
    }
    take_challenge (ims, FALSE, id, rand, autn);
}

static void
control_challenge (guint64      id,
                   const gchar *rand,
                   const gchar *autn,
                   gpointer     user_data)
{
    take_challenge (user_data, TRUE, id, rand, autn);
}

static const MMImsAccessEvents control_events = {
    .move      = control_move,
    .carries   = control_carries,
    .challenge = control_challenge,
    .measure   = control_measure,
};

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
    *vowifi = *volte && mm_ims_access_control_available ();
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
    ims->wish_waits = ((volte ? !ims->desired : ims->state != STATE_IDLE) ||
                       (vowifi ? !ims->vowifi_desired : ims->wlan_state != WLAN_NONE)) && others_have_calls (ims);
    if (ims->wish_waits) {
        watch_calls (ims);
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_RETRY, "call on the other SIM");
        g_object_unref (task);
        return;
    }
    if (volte != ims->desired)
        forget_failures (ims);
    ims->desired = volte;
    ims->vowifi_desired = vowifi;
    evaluate (ims);
    /* off is done when the bearer is released, and the modem told */
    if (!is_down (ims)) {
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
        ims->wlan_stopped = FALSE;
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

    if (ims) {
        status[MM_IMS_ACCESS_LTE] = ims->status;
        mm_ims_access_control_get_status (ims->control, &status[MM_IMS_ACCESS_WLAN]);
    }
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

typedef struct {
    Ims             *ims;
    MMImsCallAccess  access;
} CallAccessContext;

static void
add_call_access (MMBaseCall        *call,
                 CallAccessContext *ctx)
{
    MMCallState     state = mm_base_call_get_state (call);
    MMImsCallAccess access = MM_IMS_CALL_CS;

    if (state == MM_CALL_STATE_TERMINATED || state == MM_CALL_STATE_UNKNOWN)
        return;
    if (mm_ims_calls_mtk_eccci_follows_service (ctx->ims->modem, call))
        access = over_wlan (ctx->ims) ? MM_IMS_CALL_WLAN : MM_IMS_CALL_LTE;
    ctx->access = MAX (ctx->access, access);
}

static MMImsCallAccess
ims_call_access (MMIfaceModemIms *self)
{
    g_autoptr(MMCallList) list = NULL;
    CallAccessContext     ctx = { .ims = peek_ims (self), .access = MM_IMS_CALL_NONE };

    g_object_get (self, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
    if (ctx.ims && list)
        mm_call_list_foreach (list, (MMCallListForeachFunc) add_call_access, &ctx);
    return ctx.access;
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
    iface->call_access = ims_call_access;
    iface->wlan_without_radio = TRUE;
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
        /* or the card is gone */
        ims->wlan_stopped = ims->wlan_stopped || !mm_iface_modem_ims_stays_on (MM_IFACE_MODEM_IMS (modem));
        ims->wish_waits = FALSE;
        take_down (ims, "flight-mode", TRUE);
        if (!vowifi_wanted (ims))
            end_wlan (ims, "flight-mode", TRUE);
        else
            hold_ports (ims, TRUE);
        evaluate_soon (ims);
        if (!is_down (ims)) {
            ims->stop_tasks = g_list_append (ims->stop_tasks, task);
            return;
        }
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
    ims->wlan_stopped = TRUE;
    end_wlan (ims, "sim-change", FALSE);
    take_down (ims, "sim-change", FALSE);
    evaluate_soon (ims);
}

static void
valid_changed (Ims *ims)
{
    if (!mm_base_modem_get_valid (MM_BASE_MODEM (ims->modem))) {
        ims->stopped = TRUE;
        ims->wlan_stopped = TRUE;
        end_wlan (ims, "modem-reset", FALSE);
        hold_ports (ims, FALSE);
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
    ims->control = mm_ims_access_control_new (MM_IFACE_MODEM_IMS (modem), slot, &control_events, ims);
    ims->wlan = mm_ims_wlan_mtk_eccci_new (modem, modem_told, ims);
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
        ims->wlan_state = WLAN_NONE;
        ims->desired = FALSE;
        ims->vowifi_desired = FALSE;
        mm_ims_channel_mtk_eccci_end_generation (ims->channel);
        g_clear_pointer (&ims->control, mm_ims_access_control_free);
        g_clear_pointer (&ims->waiting, challenge_free);
        g_clear_pointer (&ims->calls, mm_ims_calls_mtk_eccci_free);
        mm_ims_channel_mtk_eccci_free (ims->channel);
    }
    clear_netdev (ims);
    clear_timer (&ims->timer);
    clear_timer (&ims->retry_id);
    clear_timer (&ims->evaluate_id);
    clear_timer (&ims->home_id);
    clear_timer (&ims->wlan_timer);
    hold_ports (ims, FALSE);
    g_clear_pointer (&ims->wlan, mm_ims_wlan_mtk_eccci_free);
    return_stop_tasks (ims);
    g_clear_object (&ims->calls_watch);
    g_clear_object (&ims->bearer);
    g_clear_object (&ims->card);
    g_free (ims->tunnel_dev);
    g_free (ims->tunnel_address);
    g_free (ims->tunnel_pcscf);
    g_free (ims);
    /* its call may have been what another one waits for */
    for (l = all; l; l = g_list_next (l))
        if (((Ims *) l->data)->channel)
            evaluate_soon (l->data);
}
