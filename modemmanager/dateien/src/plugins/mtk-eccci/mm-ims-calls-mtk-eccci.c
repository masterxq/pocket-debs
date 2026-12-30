/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Calls over IMS
 *
 * The IMS service (imsd) has SIP, the modem the circuit switched calls, and
 * ModemManager one object for each call, whichever way it goes. Here is the
 * way of every call that is not only circuit switched.
 *
 * Out: over IMS when the service can make calls now, there is no other call
 * and the number is an ordinary one; else ATD, as ever. One way at a time:
 *
 *   SENT       "dial" is with the service. Nothing has left the phone before
 *              its first word; without one in FIRST_WORD_LIMIT, or when the
 *              service goes, the same object is dialed with ATD
 *   LEG        the modem takes part ("leg"): ATD was given to it, the network
 *              still sees one call only
 *   DIALED     the INVITE goes out. No second attempt from here on, unless
 *              the service says that the network has no such call ("retry=cs")
 *
 * In: "incoming" makes the object, or finds the one the modem reported.
 *
 *   RINGING
 *   ORPHANED   the network was told to try another way, and calls again
 *              circuit switched some seconds later: the object goes on ringing
 *              for SECOND_WAY_LIMIT and becomes that call (adopt()), also when
 *              it was accepted meanwhile. A caller who was refused is
 *              refused there, too
 *
 *   ACTIVE     answered, whichever direction
 *   CLOSING    the client is done with it, the service has to say "ended"
 *
 * A call the modem knows nothing of (no "leg") has an index above those of
 * the modem, and is added to the list of the modem (+CLCC), which would end it
 * otherwise. The state of a call with a leg comes from the service, its
 * commands go to the modem as for any other call.
 *
 * Emergency calls are never made over IMS.
 */

#include <config.h>

#include <string.h>

#include <ModemManager.h>
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-base-modem-at.h"
#include "mm-base-sim.h"
#include "mm-call-list.h"
#include "mm-iface-modem.h"
#include "mm-iface-modem-voice.h"
#include "mm-ims-calls-mtk-eccci.h"
#include "mm-log-object.h"
#include "mm-modem-helpers.h"

#define FIRST_WORD_LIMIT 5  /* seconds */
#define ANSWER_LIMIT     5  /* until "active" after "accept" */
#define HANGUP_LIMIT     3  /* until "ended" after "hangup" */
#define SECOND_WAY_LIMIT 12 /* the second attempt of the network rang 5 s after the refusal of the first */
#define LEFTOVER_LIMIT   3  /* until the modem has ended its part of a call that is over */
#define FIRST_INDEX      128
#define ECPI_SETUP         0
#define ECPI_ID_ASSIGNED   130
#define ECPI_DISCONNECTED  133

typedef enum {
    SENT,
    LEG,
    DIALED,
    RINGING,
    ORPHANED,
    ACTIVE,
    CLOSING
} Stage;

typedef struct {
    MMImsCallsMtkEccci *owner;
    gchar               name[MM_IMS_CHANNEL_MTK_ECCCI_NAME_LEN + 1];
    MMBaseCall         *call;   /* NULL: the modem has not reported it yet, or CLOSING */
    gchar              *number; /* of the caller */
    gulong              state_id;
    Stage               stage;
    gboolean            leg;
    gboolean            incoming;
    GTask              *start;
    GList              *accepts;
    GList              *hangups;
    guint               timer;
} Entry;

/* An id of the modem that is not a call for the clients: its part of a call that is over, or one that was refused */
typedef struct {
    MMImsCallsMtkEccci *owner;
    guint               id;
    guint               timer;
} Leftover;

struct _MMImsCallsMtkEccci {
    MMBroadbandModemMtkEccci        *modem; /* not a reference */
    MMImsChannelMtkEccci            *channel;
    const MMImsCallsMtkEccciEvents  *events;
    gpointer                         user_data;
    GList                           *entries;
    GList                           *leftovers;
    GPtrArray                       *emergency; /* of the network */
    gulong                           deleted_id;
    MMCallList                      *list; /* watched for deleted_id; a weak pointer, it holds the modem */

    gint64                           refused_until; /* g_get_monotonic_time() */
    gchar                           *refused;
};

static GQuark
calls_quark (void)
{
    static GQuark quark;

    if (!quark)
        quark = g_quark_from_static_string ("mtk-eccci-ims-calls");
    return quark;
}

static MMImsCallsMtkEccci *
peek (MMBroadbandModemMtkEccci *modem)
{
    return g_object_get_qdata (G_OBJECT (modem), calls_quark ());
}

/*****************************************************************************/
/* Numbers */

/* Without what a dialler puts between the digits; NULL: not only digits */
static gchar *
plain_number (const gchar *str)
{
    GString *number = g_string_new (NULL);

    for (; str && *str; str++) {
        if (g_ascii_isdigit (*str) || (*str == '+' && !number->len))
            g_string_append_c (number, *str);
        else if (!strchr (" -.()/", *str)) {
            g_string_free (number, TRUE);
            return NULL;
        }
    }
    return g_string_free (number, !number->len);
}

/* The network writes the number of a caller in more than one way: +49..., 0049... or 0... */
static gboolean
same_caller (const gchar *a,
             const gchar *b)
{
    g_autofree gchar *plain_a = plain_number (a);
    g_autofree gchar *plain_b = plain_number (b);
    const gchar      *p = plain_a ? plain_a + strspn (plain_a, "+0") : "";
    const gchar      *q = plain_b ? plain_b + strspn (plain_b, "+0") : "";

    if (strlen (p) > strlen (q)) {
        const gchar *swap = p;

        p = q;
        q = swap;
    }
    return g_str_equal (p, q) || (strlen (p) >= 7 && g_str_has_suffix (q, p));
}

static gboolean
is_emergency (MMImsCallsMtkEccci *self,
              const gchar        *number)
{
    /* 3GPP TS 22.101 10.1, those valid without a SIM card included: rather once too often */
    static const gchar *built_in[] = { "112", "911", "000", "08", "110", "118", "119", "999" };
    g_autoptr(MMBaseSim)  sim = NULL;
    g_autofree gchar     *plain = NULL;
    const gchar          *digits;
    guint                 i;

    /* behind a service code for the own number (*31#, #31#) */
    if ((*number == '*' || *number == '#') && strchr (number + 1, '#'))
        number = strchr (number + 1, '#') + 1;
    plain = plain_number (number);
    if (!plain)
        return FALSE;
    digits = plain + (*plain == '+');
    for (i = 0; i < G_N_ELEMENTS (built_in); i++)
        if (g_str_equal (digits, built_in[i]))
            return TRUE;
    for (i = 0; i < self->emergency->len; i++)
        if (g_str_equal (digits, g_ptr_array_index (self->emergency, i)))
            return TRUE;
    g_object_get (self->modem, MM_IFACE_MODEM_SIM, &sim, NULL);
    return sim && mm_base_sim_is_emergency_number (sim, digits);
}

void
mm_ims_calls_mtk_eccci_network_emergency (MMBroadbandModemMtkEccci *modem,
                                          const gchar              *number)
{
    MMImsCallsMtkEccci *self = peek (modem);

    if (!self)
        return;
    if (!number)
        g_ptr_array_set_size (self->emergency, 0);
    else if (*number)
        g_ptr_array_add (self->emergency, g_strdup (number));
}

/*****************************************************************************/
/* Calls of ModemManager */

/* Belongs to the modem object */
static MMCallList *
peek_list (MMImsCallsMtkEccci *self)
{
    MMCallList *list = NULL;

    g_object_get (self->modem, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
    if (list)
        g_object_unref (list);
    return list;
}

static void
count_other (MMBaseCall *call,
             gpointer   *ctx)
{
    MMCallState state = mm_base_call_get_state (call);

    if (call != ctx[0] && state != MM_CALL_STATE_TERMINATED && state != MM_CALL_STATE_UNKNOWN)
        ctx[1] = call;
}

/* Another call than this one, of the same SIM */
static MMBaseCall *
other_call (MMImsCallsMtkEccci *self,
            MMBaseCall         *call)
{
    MMCallList *list = peek_list (self);
    gpointer    ctx[2] = { call, NULL };

    if (list)
        mm_call_list_foreach (list, (MMCallListForeachFunc) count_other, ctx);
    return ctx[1];
}

static Entry *
find_call (MMImsCallsMtkEccci *self,
           MMBaseCall         *call)
{
    GList *l;

    for (l = self->entries; l; l = g_list_next (l))
        if (((Entry *) l->data)->call == call)
            return l->data;
    return NULL;
}

static Entry *
find_name (MMImsCallsMtkEccci *self,
           const gchar        *name)
{
    GList *l;

    for (l = self->entries; l; l = g_list_next (l))
        if (((Entry *) l->data)->stage != ORPHANED && g_str_equal (((Entry *) l->data)->name, name))
            return l->data;
    return NULL;
}

gboolean
mm_ims_calls_mtk_eccci_only_ims (MMBroadbandModemMtkEccci *modem,
                                 MMBaseCall               *call)
{
    MMImsCallsMtkEccci *self = peek (modem);
    GList              *l;

    for (l = self ? self->entries : NULL; l; l = g_list_next (l)) {
        Entry *entry = l->data;

        if (!entry->leg && entry->call && (!call || entry->call == call))
            return TRUE;
    }
    return FALSE;
}

/*****************************************************************************/
/* Entries */

static void call_state_changed (Entry *entry);

static void
set_timer (Entry       *entry,
           guint        seconds,
           GSourceFunc  func)
{
    if (entry->timer)
        g_source_remove (entry->timer);
    entry->timer = func ? g_timeout_add_seconds (seconds, func, entry) : 0;
}

static void
return_tasks (GList        **tasks,
              const GError  *error)
{
    GList *list = g_steal_pointer (tasks);
    GList *l;

    for (l = list; l; l = g_list_next (l)) {
        if (error)
            g_task_return_error (l->data, g_error_copy (error));
        else
            g_task_return_boolean (l->data, TRUE);
        g_object_unref (l->data);
    }
    g_list_free (list);
}

static void
detach (Entry *entry)
{
    if (!entry->call)
        return;
    g_signal_handler_disconnect (entry->call, entry->state_id);
    g_clear_object (&entry->call);
}

static void
attach (Entry      *entry,
        MMBaseCall *call)
{
    entry->call = g_object_ref (call);
    entry->state_id = g_signal_connect_swapped (call, "state-changed", G_CALLBACK (call_state_changed), entry);
}

/* A client deleted the object: it has no path any more */
static void
call_deleted (MMImsCallsMtkEccci *self)
{
    GList *l;

    for (l = self->entries; l; l = g_list_next (l)) {
        Entry *entry = l->data;

        if (entry->call && !mm_base_call_get_path (entry->call)) {
            mm_base_call_change_state (entry->call, MM_CALL_STATE_TERMINATED, MM_CALL_STATE_REASON_TERMINATED);
            return;
        }
    }
}

static void
watch_list (MMImsCallsMtkEccci *self,
            MMCallList         *list)
{
    if (self->list == list)
        return;
    if (self->list) {
        g_signal_handler_disconnect (self->list, self->deleted_id);
        g_object_remove_weak_pointer (G_OBJECT (self->list), (gpointer *) &self->list);
    }
    self->list = list;
    if (!list)
        return;
    g_object_add_weak_pointer (G_OBJECT (list), (gpointer *) &self->list);
    self->deleted_id = g_signal_connect_swapped (list, MM_CALL_DELETED, G_CALLBACK (call_deleted), self);
}

static Entry *
entry_new (MMImsCallsMtkEccci *self,
           const gchar        *name,
           Stage               stage)
{
    Entry *entry = g_new0 (Entry, 1);

    entry->owner = self;
    g_strlcpy (entry->name, name, sizeof (entry->name));
    entry->stage = stage;
    self->entries = g_list_append (self->entries, entry);
    watch_list (self, peek_list (self));
    return entry;
}

/* No tasks may be left */
static void
entry_free (Entry *entry)
{
    MMImsCallsMtkEccci *self = entry->owner;

    self->entries = g_list_remove (self->entries, entry);
    set_timer (entry, 0, NULL);
    detach (entry);
    g_free (entry->number);
    g_free (entry);
}

static void
set_free_index (MMBaseCall *call)
{
    static guint last;

    last = (last + 1) % 100;
    mm_base_call_set_index (call, FIRST_INDEX + last);
}

static MMCallStateReason
end_reason (const gchar *reason)
{
    if (g_str_equal (reason, "refused"))
        return MM_CALL_STATE_REASON_REFUSED_OR_BUSY;
    if (g_str_equal (reason, "local-hangup") || g_str_equal (reason, "remote-hangup"))
        return MM_CALL_STATE_REASON_TERMINATED;
    return MM_CALL_STATE_REASON_ERROR;
}

/* The end of the entry and of the call object; ends the waiting of the clients */
static void
entry_over (Entry             *entry,
            MMCallStateReason  reason)
{
    g_autoptr(GError)      error = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_ABORTED, "the call has ended");
    g_autoptr(MMBaseCall)  call = entry->call ? g_object_ref (entry->call) : NULL;
    g_autoptr(GTask)       start = g_steal_pointer (&entry->start);
    GList                 *accepts = g_steal_pointer (&entry->accepts);
    GList                 *hangups = g_steal_pointer (&entry->hangups);

    entry_free (entry);
    if (call)
        mm_base_call_change_state (call, MM_CALL_STATE_TERMINATED, reason);
    if (start)
        g_task_return_error (start, g_error_copy (error));
    return_tasks (&accepts, error);
    return_tasks (&hangups, NULL);
}

/*****************************************************************************/
/* What the modem still has of a call that is over */

static void
leftover_free (Leftover *leftover)
{
    leftover->owner->leftovers = g_list_remove (leftover->owner->leftovers, leftover);
    if (leftover->timer)
        g_source_remove (leftover->timer);
    g_free (leftover);
}

static Leftover *
find_leftover (MMImsCallsMtkEccci *self,
               guint               id)
{
    GList *l;

    for (l = self->leftovers; l; l = g_list_next (l))
        if (((Leftover *) l->data)->id == id)
            return l->data;
    return NULL;
}

static gboolean
leftover_end_cb (Leftover *leftover)
{
    g_autofree gchar *cmd = g_strdup_printf ("+CHLD=1%u", leftover->id);

    mm_obj_warn (leftover->owner->modem, "the modem still has call %u, which is over: ending it", leftover->id);
    mm_base_modem_at_command (MM_BASE_MODEM (leftover->owner->modem), cmd, 60, FALSE, NULL, NULL);
    leftover->timer = 0;
    leftover_free (leftover);
    return G_SOURCE_REMOVE;
}

static void
leftover_new (MMImsCallsMtkEccci *self,
              guint               id)
{
    Leftover *leftover;

    if (!id || find_leftover (self, id))
        return;
    leftover = g_new0 (Leftover, 1);
    leftover->owner = self;
    leftover->id = id;
    leftover->timer = g_timeout_add_seconds (LEFTOVER_LIMIT, (GSourceFunc) leftover_end_cb, leftover);
    self->leftovers = g_list_append (self->leftovers, leftover);
}

/*****************************************************************************/
/* ATD */

typedef struct {
    MMBaseCall   *call;
    GCancellable *cancellable;
    gulong        state_id;
    GTask        *start; /* NULL: the client has its answer already */
} Atd;

static MMBaseCallClass *
circuit_switched (void)
{
    return g_type_class_peek (MM_TYPE_BASE_CALL);
}

/* The result of ATD comes on the command channel, which is of no use for others until then */
static void
atd_state_changed (Atd *atd)
{
    if (mm_base_call_get_state (atd->call) == MM_CALL_STATE_TERMINATED)
        g_cancellable_cancel (atd->cancellable);
}

static void
atd_ready (MMBaseCall   *call,
           GAsyncResult *res,
           Atd          *atd)
{
    g_autoptr(GError)  error = NULL;
    gboolean           ok = circuit_switched ()->start_finish (call, res, &error);
    MMCallStateReason  reason = MM_CALL_STATE_REASON_UNKNOWN;

    g_signal_handler_disconnect (call, atd->state_id);
    if (atd->start && ok)
        g_task_return_boolean (atd->start, TRUE);
    else if (atd->start)
        g_task_return_error (atd->start, g_steal_pointer (&error));
    else if (!ok && mm_base_call_get_state (call) != MM_CALL_STATE_TERMINATED) {
        mm_obj_warn (call, "couldn't start call: %s", error->message);
        if (g_error_matches (error, MM_CONNECTION_ERROR, MM_CONNECTION_ERROR_NO_DIALTONE))
            reason = MM_CALL_STATE_REASON_ERROR;
        else if (error->domain == MM_CONNECTION_ERROR)
            reason = MM_CALL_STATE_REASON_REFUSED_OR_BUSY;
        mm_base_call_change_state (call, MM_CALL_STATE_TERMINATED, reason);
    }
    g_clear_object (&atd->start);
    g_object_unref (atd->cancellable);
    g_object_unref (atd->call);
    g_free (atd);
}

/* Takes the task */
static void
dial_circuit_switched (MMImsCallsMtkEccci *self,
                       MMBaseCall         *call,
                       GTask              *start)
{
    Atd *atd = g_new0 (Atd, 1);

    mm_broadband_modem_mtk_eccci_calls_changed (self->modem, FALSE);
    mm_base_call_set_index (call, 0);
    if (mm_base_call_get_state (call) != MM_CALL_STATE_DIALING)
        mm_base_call_change_state (call, MM_CALL_STATE_DIALING, MM_CALL_STATE_REASON_OUTGOING_STARTED);
    atd->call = g_object_ref (call);
    atd->cancellable = g_cancellable_new ();
    atd->start = start;
    atd->state_id = g_signal_connect_swapped (call, "state-changed", G_CALLBACK (atd_state_changed), atd);
    circuit_switched ()->start (call, atd->cancellable, (GAsyncReadyCallback) atd_ready, atd);
}

/* The one place where a call that was meant for IMS goes to ATD */
static void
fall_back (Entry       *entry,
           const gchar *why)
{
    MMImsCallsMtkEccci    *self = entry->owner;
    g_autoptr(MMBaseCall)  call = g_object_ref (entry->call);
    GTask                 *start = g_steal_pointer (&entry->start);

    mm_obj_msg (call, "not over IMS (%s): dialing circuit switched", why);
    entry_free (entry);
    dial_circuit_switched (self, call, start);
}

/*****************************************************************************/
/* The way is the modem's now */

static void
hangup_after_move_ready (MMBaseCall   *call,
                         GAsyncResult *res,
                         GTask        *task)
{
    GError *error = NULL;

    if (!MM_BASE_CALL_GET_CLASS (call)->hangup_finish (call, res, &error))
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
accept_after_move_ready (MMBaseCall   *call,
                         GAsyncResult *res,
                         GTask        *task)
{
    GError *error = NULL;
    GList  *accepts = g_task_get_task_data (task);

    if (!circuit_switched ()->accept_finish (call, res, &error))
        mm_obj_warn (call, "couldn't accept call: %s", error->message);
    return_tasks (&accepts, error);
    g_clear_error (&error);
    g_object_unref (task);
}

/* From here on an ordinary circuit switched call; id 0: not known yet */
static void
hand_over (Entry *entry,
           guint  id)
{
    MMImsCallsMtkEccci    *self = entry->owner;
    g_autoptr(MMBaseCall)  call = entry->call ? g_object_ref (entry->call) : NULL;
    gboolean               was_leg = entry->leg;
    gboolean               ringing = entry->stage == RINGING || entry->stage == ORPHANED;
    GTask                 *start = g_steal_pointer (&entry->start);
    GList                 *accepts = g_steal_pointer (&entry->accepts);
    GList                 *hangups = g_steal_pointer (&entry->hangups);

    entry_free (entry);
    mm_broadband_modem_mtk_eccci_calls_changed (self->modem, TRUE);
    if (!call)
        return;
    if (id || !was_leg)
        mm_base_call_set_index (call, id);
    if (start) {
        g_task_return_boolean (start, TRUE);
        g_object_unref (start);
    }
    if (hangups) {
        /* the first one is done for all */
        GTask *first = hangups->data;

        hangups = g_list_delete_link (hangups, hangups);
        return_tasks (&hangups, NULL);
        MM_BASE_CALL_GET_CLASS (call)->hangup (call, (GAsyncReadyCallback) hangup_after_move_ready, first);
    }
    if (accepts && ringing) {
        GTask *task = g_task_new (call, NULL, NULL, NULL);

        g_task_set_task_data (task, accepts, NULL);
        circuit_switched ()->accept (call, (GAsyncReadyCallback) accept_after_move_ready, task);
    } else
        return_tasks (&accepts, NULL);
}

/*****************************************************************************/
/* Ends */

static gboolean
second_way_cb (Entry *entry)
{
    entry->timer = 0;
    mm_obj_info (entry->owner->modem, "the call did not come another way");
    entry_over (entry, MM_CALL_STATE_REASON_TERMINATED);
    return G_SOURCE_REMOVE;
}

/* The caller will be put through circuit switched */
static void
orphan (Entry *entry)
{
    entry->stage = ORPHANED;
    set_timer (entry, SECOND_WAY_LIMIT, (GSourceFunc) second_way_cb);
}

/* The service does not do what it has to: it ends its calls when the channel goes */
static gboolean
limit_cb (Entry *entry)
{
    entry->timer = 0;
    mm_obj_warn (entry->owner->modem, "the IMS service does not answer for a call");
    mm_ims_channel_mtk_eccci_drop (entry->owner->channel);
    return G_SOURCE_REMOVE;
}

/* Somebody else ended the call object */
static void
call_state_changed (Entry *entry)
{
    MMImsCallsMtkEccci *self = entry->owner;
    GTask              *start;
    GList              *accepts;
    GList              *hangups;

    if (mm_base_call_get_state (entry->call) != MM_CALL_STATE_TERMINATED)
        return;
    if (entry->stage == ORPHANED) {
        entry_over (entry, MM_CALL_STATE_REASON_TERMINATED);
        return;
    }
    detach (entry);
    entry->stage = CLOSING;
    start = g_steal_pointer (&entry->start);
    accepts = g_steal_pointer (&entry->accepts);
    hangups = g_steal_pointer (&entry->hangups);
    set_timer (entry, HANGUP_LIMIT, (GSourceFunc) limit_cb);
    mm_ims_channel_mtk_eccci_hangup (self->channel, entry->name, NULL);
    if (start) {
        g_task_return_new_error (start, MM_CORE_ERROR, MM_CORE_ERROR_ABORTED, "the call has ended");
        g_object_unref (start);
    }
    if (accepts) {
        g_autoptr(GError) error = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_ABORTED, "the call has ended");

        return_tasks (&accepts, error);
    }
    return_tasks (&hangups, NULL);
}

static void
remember_refused (MMImsCallsMtkEccci *self,
                  Entry              *entry)
{
    g_free (self->refused);
    self->refused = g_strdup (entry->number);
    self->refused_until = g_get_monotonic_time () + SECOND_WAY_LIMIT * G_USEC_PER_SEC;
}

void
mm_ims_calls_mtk_eccci_lost (MMImsCallsMtkEccci *self)
{
    GList *list = g_list_copy (self->entries);
    GList *l;

    for (l = list; l; l = g_list_next (l)) {
        Entry *entry = l->data;

        if (!g_list_find (self->entries, entry))
            continue;
        if (!entry->call) {
            entry_over (entry, MM_CALL_STATE_REASON_UNKNOWN);
            continue;
        }
        switch (entry->stage) {
        case SENT:
            if (entry->hangups)
                entry_over (entry, MM_CALL_STATE_REASON_TERMINATED);
            else
                fall_back (entry, "the IMS service has gone");
            break;
        case LEG:
            /* the modem has it and goes on, or not */
            hand_over (entry, 0);
            break;
        case RINGING:
            if (entry->leg)
                hand_over (entry, 0);
            else if (entry->hangups)
                entry_over (entry, MM_CALL_STATE_REASON_TERMINATED);
            else
                orphan (entry);
            break;
        case DIALED:
        case ACTIVE:
            /* Whether it reached the other side is not known: not dialed again */
            leftover_new (self, entry->leg ? mm_base_call_get_index (entry->call) : 0);
            entry_over (entry, entry->hangups ? MM_CALL_STATE_REASON_TERMINATED : MM_CALL_STATE_REASON_ERROR);
            break;
        case ORPHANED:
        case CLOSING:
        default:
            break;
        }
    }
    g_list_free (list);
}

/*****************************************************************************/
/* Incoming calls */

typedef struct {
    MMImsCallsMtkEccci *self;
    const gchar        *number;
    MMBaseCall         *found;
} FindCallerContext;

static void
find_caller_cb (MMBaseCall        *call,
                FindCallerContext *ctx)
{
    MMCallState state = mm_base_call_get_state (call);

    if (mm_base_call_get_direction (call) == MM_CALL_DIRECTION_INCOMING &&
        (state == MM_CALL_STATE_RINGING_IN || state == MM_CALL_STATE_WAITING) &&
        !find_call (ctx->self, call) && same_caller (mm_base_call_get_number (call), ctx->number))
        ctx->found = call;
}

/* One of the modem that rings */
static MMBaseCall *
find_caller (MMImsCallsMtkEccci *self,
             const gchar        *number)
{
    MMCallList        *list = peek_list (self);
    FindCallerContext  ctx = { self, number, NULL };

    if (list)
        mm_call_list_foreach (list, (MMCallListForeachFunc) find_caller_cb, &ctx);
    return ctx.found;
}

/* The caller did not wait for the second way and calls anew */
static gboolean
again (MMImsCallsMtkEccci             *self,
       const MMImsChannelMtkEccciCall *word)
{
    GList *l;

    for (l = self->entries; l; l = g_list_next (l)) {
        Entry *entry = l->data;

        if (entry->stage != ORPHANED || !same_caller (entry->number, word->number))
            continue;
        g_strlcpy (entry->name, word->call, sizeof (entry->name));
        entry->stage = RINGING;
        set_timer (entry, 0, NULL);
        if (entry->accepts) {
            set_timer (entry, ANSWER_LIMIT, (GSourceFunc) limit_cb);
            mm_ims_channel_mtk_eccci_accept (self->channel, word->call);
        }
        return TRUE;
    }
    return FALSE;
}

static void
incoming (MMImsCallsMtkEccci             *self,
          const MMImsChannelMtkEccciCall *word)
{
    MMCallList   *list = peek_list (self);
    MMCallInfo    info = { 0 };
    MMBaseCall   *call;
    Entry        *entry;
    static guint  last;

    if (find_name (self, word->call))
        return;
    call = find_caller (self, word->number);
    if (word->leg) {
        entry = entry_new (self, word->call, RINGING);
        entry->leg = TRUE;
        entry->incoming = TRUE;
        entry->number = g_strdup (word->number);
        if (call)
            attach (entry, call);
        return;
    }
    if (again (self, word))
        return;
    if (call || !self->events->wanted (self->user_data)) {
        mm_obj_info (self->modem, "a call over IMS is refused: %s", call ? "it is here already" : "not wanted");
        mm_ims_channel_mtk_eccci_hangup (self->channel, word->call, "other-way");
        return;
    }
    if (other_call (self, NULL) || self->entries || self->events->others_busy (self->user_data)) {
        mm_obj_info (self->modem, "a call over IMS is refused: there is another one");
        mm_ims_channel_mtk_eccci_hangup (self->channel, word->call, "busy");
        return;
    }

    if (!list) {
        mm_ims_channel_mtk_eccci_hangup (self->channel, word->call, "other-way");
        return;
    }
    last = (last + 1) % 27;
    info.index = 228 + last; /* not one of set_free_index() */
    info.direction = MM_CALL_DIRECTION_INCOMING;
    info.state = MM_CALL_STATE_RINGING_IN;
    info.number = (gchar *) word->number;
    mm_broadband_modem_mtk_eccci_calls_changed (self->modem, FALSE);
    mm_iface_modem_voice_report_call (MM_IFACE_MODEM_VOICE (self->modem), &info);
    call = mm_call_list_get_call_by_index (list, (guint8) info.index);
    if (!call) {
        mm_ims_channel_mtk_eccci_hangup (self->channel, word->call, "other-way");
        return;
    }
    entry = entry_new (self, word->call, RINGING);
    entry->incoming = TRUE;
    entry->number = g_strdup (word->number);
    attach (entry, call);
    mm_obj_info (call, "incoming call over IMS");
}

/* The same call, circuit switched now */
static void
adopt (Entry       *entry,
       guint        id,
       const gchar *number)
{
    mm_obj_info (entry->call, "comes circuit switched now, as call %u", id);
    if (entry->stage == RINGING) {
        entry->stage = ORPHANED;
        mm_ims_channel_mtk_eccci_hangup (entry->owner->channel, entry->name, "other-way");
    }
    if (!mm_base_call_get_number (entry->call) && number)
        mm_base_call_set_number (entry->call, number);
    hand_over (entry, id);
}

/* An incoming call of the modem that is new; TRUE: it became the object of a call over IMS */
static gboolean
try_adopt (MMImsCallsMtkEccci *self,
           guint               id,
           const gchar        *number)
{
    MMCallList *list = peek_list (self);
    GList      *l;

    if (!list || mm_call_list_get_call_by_index (list, (guint8) id))
        return FALSE;
    for (l = self->entries; l; l = g_list_next (l)) {
        Entry *entry = l->data;

        if (entry->leg || !entry->call || entry->hangups || (entry->stage != RINGING && entry->stage != ORPHANED))
            continue;
        /* the number can come later than the call, or on one way only; nobody else is expected while this waits */
        if (same_caller (entry->number, number) || (entry->stage == ORPHANED && (!number || !entry->number))) {
            adopt (entry, id, number);
            return TRUE;
        }
    }
    return FALSE;
}

gboolean
mm_ims_calls_mtk_eccci_announced (MMBroadbandModemMtkEccci *modem,
                                  guint                     id,
                                  const gchar              *number)
{
    MMImsCallsMtkEccci *self = peek (modem);
    GList              *l;

    if (!self)
        return FALSE;
    if (g_get_monotonic_time () < self->refused_until && same_caller (self->refused, number)) {
        mm_obj_info (modem, "call %u is the one that was refused over IMS", id);
        return TRUE;
    }
    /* the modem does not know that there is a call, and could not hold it */
    for (l = (number && *number) ? self->entries : NULL; l; l = g_list_next (l)) {
        Entry *entry = l->data;

        if (entry->call && !entry->leg && entry->stage != ORPHANED && !same_caller (entry->number, number)) {
            mm_obj_info (modem, "call %u is refused: there is one over IMS", id);
            return TRUE;
        }
    }
    return FALSE;
}

/*****************************************************************************/
/* Calls as the modem reports them */

/* An id of the modem for an outgoing call with a leg */
static gboolean
take_leg_id (MMImsCallsMtkEccci *self,
             guint               id)
{
    GList *l;

    for (l = self->entries; l; l = g_list_next (l)) {
        Entry *entry = l->data;

        if (entry->leg && !entry->incoming && entry->call && !mm_base_call_get_index (entry->call)) {
            mm_base_call_set_index (entry->call, id);
            return TRUE;
        }
    }
    return FALSE;
}

static Entry *
find_leg (MMImsCallsMtkEccci *self,
          guint               id)
{
    GList *l;

    for (l = self->entries; l; l = g_list_next (l)) {
        Entry *entry = l->data;

        if (entry->leg && entry->call && mm_base_call_get_index (entry->call) == id)
            return entry;
    }
    return NULL;
}

gboolean
mm_ims_calls_mtk_eccci_progress (MMBroadbandModemMtkEccci *modem,
                                 guint                     id,
                                 guint                     type,
                                 gboolean                  incoming_call,
                                 const gchar              *number)
{
    MMImsCallsMtkEccci *self = peek (modem);
    Leftover           *leftover;

    if (!self)
        return FALSE;
    if ((leftover = find_leftover (self, id))) {
        if (type == ECPI_DISCONNECTED)
            leftover_free (leftover);
        return TRUE;
    }
    if (!self->entries)
        return FALSE;
    if (type == ECPI_SETUP && incoming_call) {
        try_adopt (self, id, number);
        return FALSE;
    }
    if (type == ECPI_ID_ASSIGNED && !incoming_call)
        return take_leg_id (self, id);
    return !!find_leg (self, id);
}

void
mm_ims_calls_mtk_eccci_reported (MMBroadbandModemMtkEccci *modem)
{
    MMImsCallsMtkEccci *self = peek (modem);
    GList              *l;

    for (l = self ? self->entries : NULL; l; l = g_list_next (l)) {
        Entry      *entry = l->data;
        MMBaseCall *call;

        if (entry->leg && !entry->call && entry->stage != CLOSING && (call = find_caller (self, entry->number)))
            attach (entry, call);
    }
}

GList *
mm_ims_calls_mtk_eccci_complete_list (MMBroadbandModemMtkEccci *modem,
                                      GList                    *list)
{
    MMImsCallsMtkEccci *self = peek (modem);
    MMCallList         *calls;
    GList              *l;
    GList              *next;

    if (!self || (!self->entries && !self->leftovers))
        return list;
    calls = peek_list (self);
    for (l = list; l; l = next) {
        MMCallInfo *info = l->data;
        Entry      *entry;

        next = g_list_next (l);
        if (find_leftover (self, info->index)) {
            list = g_list_remove_link (list, l);
            mm_3gpp_call_info_list_free (l);
            continue;
        }
        if (info->direction == MM_CALL_DIRECTION_INCOMING &&
            (info->state == MM_CALL_STATE_RINGING_IN || info->state == MM_CALL_STATE_WAITING))
            try_adopt (self, info->index, info->number);
        else if (info->direction == MM_CALL_DIRECTION_OUTGOING && calls &&
                 !mm_call_list_get_call_by_index (calls, (guint8) info->index))
            take_leg_id (self, info->index);
        if ((entry = find_leg (self, info->index)))
            info->state = mm_base_call_get_state (entry->call);
    }
    for (l = self->entries; l; l = g_list_next (l)) {
        Entry      *entry = l->data;
        MMCallInfo *info;
        GList      *m;
        guint       id = entry->call ? mm_base_call_get_index (entry->call) : 0;

        for (m = list; m && ((MMCallInfo *) m->data)->index != id; m = g_list_next (m));
        if (!id || m)
            continue;
        info = g_slice_new0 (MMCallInfo);
        info->index = id;
        info->direction = mm_base_call_get_direction (entry->call);
        info->state = mm_base_call_get_state (entry->call);
        info->number = g_strdup (mm_base_call_get_number (entry->call));
        list = g_list_append (list, info);
    }
    return list;
}

/*****************************************************************************/
/* What the service says */

static void
ended (Entry                          *entry,
       const MMImsChannelMtkEccciCall *word)
{
    MMImsCallsMtkEccci *self = entry->owner;

    if (entry->call && entry->leg)
        /* the modem hears of the end from the owner of its media */
        leftover_new (self, mm_base_call_get_index (entry->call));
    if (entry->call && word->retry && !entry->leg && !entry->hangups) {
        if (entry->stage == SENT || entry->stage == DIALED) {
            fall_back (entry, word->reason);
            return;
        }
        if (entry->stage == RINGING) {
            mm_obj_info (entry->call, "refused over IMS (%s): waiting for it to come circuit switched", word->reason);
            orphan (entry);
            return;
        }
    }
    entry_over (entry, end_reason (word->reason));
}

void
mm_ims_calls_mtk_eccci_word (MMImsCallsMtkEccci             *self,
                             const MMImsChannelMtkEccciCall *word)
{
    Entry *entry;

    if (g_str_equal (word->state, "incoming")) {
        incoming (self, word);
        return;
    }
    entry = find_name (self, word->call);
    if (!entry)
        return;
    if (g_str_equal (word->state, "ended")) {
        ended (entry, word);
        return;
    }
    if (g_str_equal (word->state, "moved")) {
        hand_over (entry, 0);
        return;
    }
    if (entry->stage == CLOSING)
        return;
    if (g_str_equal (word->state, "leg")) {
        if (entry->stage != SENT || entry->hangups)
            return;
        entry->stage = LEG;
        entry->leg = TRUE;
        set_timer (entry, 0, NULL);
        dial_circuit_switched (self, entry->call, g_steal_pointer (&entry->start));
    } else if (g_str_equal (word->state, "dialing")) {
        if (entry->stage != SENT && entry->stage != LEG)
            return;
        entry->stage = DIALED;
        if (!entry->hangups)
            set_timer (entry, 0, NULL);
        if (entry->start) {
            g_autoptr(GTask) start = g_steal_pointer (&entry->start);

            g_task_return_boolean (start, TRUE);
        }
    } else if (g_str_equal (word->state, "ringing")) {
        if (entry->stage == DIALED && entry->call)
            mm_base_call_change_state (entry->call, MM_CALL_STATE_RINGING_OUT, MM_CALL_STATE_REASON_OUTGOING_STARTED);
    } else if (g_str_equal (word->state, "active")) {
        if ((entry->stage != DIALED && entry->stage != RINGING) || !entry->call)
            return;
        entry->stage = ACTIVE;
        if (entry->hangups)
            return;
        set_timer (entry, 0, NULL);
        mm_base_call_change_state (entry->call, MM_CALL_STATE_ACTIVE, MM_CALL_STATE_REASON_ACCEPTED);
        return_tasks (&entry->accepts, NULL);
    }
}

/*****************************************************************************/
/* What the clients want */

gboolean
mm_ims_calls_mtk_eccci_start (MMBroadbandModemMtkEccci *modem,
                              MMBaseCall               *call,
                              GAsyncReadyCallback       callback,
                              gpointer                  user_data)
{
    MMImsCallsMtkEccci *self = peek (modem);
    const gchar        *dialled = mm_base_call_get_number (call);
    g_autofree gchar   *number = NULL;
    g_autofree gchar   *name = NULL;
    static guint        last;
    Entry              *entry;

    if (!self)
        return FALSE;
    if (is_emergency (self, dialled)) {
        mm_ims_calls_mtk_eccci_hangup_all (modem);
        return FALSE;
    }
    if (mm_ims_calls_mtk_eccci_only_ims (modem, NULL)) {
        /* the modem would make it beside the one it does not know */
        g_task_report_new_error (call, callback, user_data, mm_ims_calls_mtk_eccci_start, MM_CORE_ERROR,
                                 MM_CORE_ERROR_UNSUPPORTED, "no second call beside one over IMS");
        return TRUE;
    }
    number = plain_number (dialled);
    if (!number || strlen (number) < 4 || self->entries || other_call (self, call) ||
        self->events->others_busy (self->user_data) || !self->events->can_dial (self->user_data))
        return FALSE;

    name = g_strdup_printf ("m%u", ++last);
    entry = entry_new (self, name, SENT);
    entry->start = g_task_new (call, NULL, callback, user_data);
    attach (entry, call);
    set_free_index (call);
    set_timer (entry, FIRST_WORD_LIMIT, (GSourceFunc) limit_cb);
    mm_obj_info (call, "dialing over IMS");
    /* a channel that is gone by now is told as lost, and that dials circuit switched */
    mm_ims_channel_mtk_eccci_dial (self->channel, name, number);
    return TRUE;
}

gboolean
mm_ims_calls_mtk_eccci_accept (MMBroadbandModemMtkEccci *modem,
                               MMBaseCall               *call,
                               GAsyncReadyCallback       callback,
                               gpointer                  user_data)
{
    MMImsCallsMtkEccci *self = peek (modem);
    Entry              *entry = self ? find_call (self, call) : NULL;
    gboolean            first;

    if (!entry || entry->leg)
        return FALSE;
    first = !entry->accepts;
    entry->accepts = g_list_append (entry->accepts, g_task_new (call, NULL, callback, user_data));
    if (first && entry->stage == RINGING && !entry->hangups) {
        set_timer (entry, ANSWER_LIMIT, (GSourceFunc) limit_cb);
        mm_ims_channel_mtk_eccci_accept (self->channel, entry->name);
    }
    return TRUE;
}

static void
hang_up (Entry *entry,
         GTask *task)
{
    MMImsCallsMtkEccci *self = entry->owner;
    gboolean            first = !entry->hangups;

    if (task)
        entry->hangups = g_list_append (entry->hangups, task);
    if (entry->stage == RINGING || entry->stage == ORPHANED)
        remember_refused (self, entry);
    if (entry->stage == ORPHANED) {
        entry_over (entry, MM_CALL_STATE_REASON_TERMINATED);
        return;
    }
    if (first) {
        set_timer (entry, HANGUP_LIMIT, (GSourceFunc) limit_cb);
        mm_ims_channel_mtk_eccci_hangup (self->channel, entry->name, NULL);
    }
}

gboolean
mm_ims_calls_mtk_eccci_hangup (MMBroadbandModemMtkEccci *modem,
                               MMBaseCall               *call,
                               GAsyncReadyCallback       callback,
                               gpointer                  user_data)
{
    MMImsCallsMtkEccci *self = peek (modem);
    Entry              *entry = self ? find_call (self, call) : NULL;

    if (!entry || entry->leg)
        return FALSE;
    hang_up (entry, g_task_new (call, NULL, callback, user_data));
    return TRUE;
}

void
mm_ims_calls_mtk_eccci_hangup_all (MMBroadbandModemMtkEccci *modem)
{
    MMImsCallsMtkEccci *self = peek (modem);
    GList              *list = self ? g_list_copy (self->entries) : NULL;
    GList              *l;

    for (l = list; l; l = g_list_next (l)) {
        Entry *entry = l->data;

        /* an end of the object is also the end for the service */
        if (g_list_find (self->entries, entry) && !entry->leg && entry->call) {
            if (entry->incoming && entry->stage != ACTIVE)
                remember_refused (self, entry);
            mm_base_call_change_state (entry->call, MM_CALL_STATE_TERMINATED, MM_CALL_STATE_REASON_TERMINATED);
        }
    }
    g_list_free (list);
}

/*****************************************************************************/

MMImsCallsMtkEccci *
mm_ims_calls_mtk_eccci_new (MMBroadbandModemMtkEccci        *modem,
                            MMImsChannelMtkEccci            *channel,
                            const MMImsCallsMtkEccciEvents  *events,
                            gpointer                         user_data)
{
    MMImsCallsMtkEccci *self = g_new0 (MMImsCallsMtkEccci, 1);

    self->modem = modem;
    self->channel = channel;
    self->events = events;
    self->user_data = user_data;
    self->emergency = g_ptr_array_new_with_free_func (g_free);
    g_object_set_qdata (G_OBJECT (modem), calls_quark (), self);
    return self;
}

void
mm_ims_calls_mtk_eccci_free (MMImsCallsMtkEccci *self)
{
    g_object_set_qdata (G_OBJECT (self->modem), calls_quark (), NULL);
    while (self->entries)
        entry_over (self->entries->data, MM_CALL_STATE_REASON_UNKNOWN);
    while (self->leftovers)
        leftover_free (self->leftovers->data);
    watch_list (self, NULL);
    g_ptr_array_unref (self->emergency);
    g_free (self->refused);
    g_free (self);
}
