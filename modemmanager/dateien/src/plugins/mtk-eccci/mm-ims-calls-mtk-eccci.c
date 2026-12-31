/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Calls over IMS
 *
 * The IMS service (imsd) has SIP, the modem the circuit switched calls, and
 * ModemManager one object for each call, whichever way it goes. Here is the
 * way of every call that is not only circuit switched.
 *
 * Out: over IMS when the service can make calls now, there is no circuit
 * switched call and the number is an ordinary one; else ATD, as ever. One way
 * at a time:
 *
 *   WAITS      the modem is asked for the emergency numbers of the network, and
 *              before that the active call is held. The service knows nothing
 *              of this call yet
 *   SENT       "dial" is with the service. Nothing has left the phone before
 *              its first word; without one in FIRST_WORD_LIMIT, or when the
 *              service goes, the same object is dialed with ATD
 *   LEG        the modem takes part ("leg"): ATD was given to it, the network
 *              still sees one call only. Without another word in LEG_LIMIT the
 *              call is the modem's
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
 *   ACTIVE     answered, whichever direction; on hold as well
 *   CLOSING    the client is done with it, the service has to say "ended"
 *
 * A call the modem knows nothing of (no "leg") has an index above those of
 * the modem, and is added to the list of the modem (+CLCC), which would end it
 * otherwise.
 *
 * A call with a leg has its sound and its context in the modem, which gives it
 * an id as to a circuit switched one. Its states come from the service, but
 * +ECPI 133 ends it, too: whichever is first. The commands go to the modem,
 * which asks the service (ATA, AT+CHLD=1<id>, AT+VTS), only holding does not:
 * AT+CHLD=2 is refused for it. The modem has no list of the calls meanwhile:
 * +CLCC is an error, so nothing is compared with it. "moved", or when the service goes: the modem
 * has it alone, an ordinary call with the same id.
 *
 *   Out  "dial", "leg", ATD with exactly that number, +ECPI 130 with the id,
 *        "dialing". When the network has no such call the modem dials circuit
 *        switched by itself: "moved", and no second ATD
 *   In   +EAIC, approved at once as for every call, for the service waits for
 *        it. Then "incoming" and +ECPI 0, in either order: announced(),
 *        incoming(), mm_ims_calls_mtk_eccci_reported()
 *
 * Two calls: both go over IMS or both circuit switched, on one SIM card. The
 * modem knows of no call over IMS without a leg and would answer, or dial,
 * beside it. So while there is one, a call that it announces is refused, on the
 * other SIM card as well, and a second one is never dialed circuit switched:
 * when it cannot go over IMS it fails. "switch" has the order: one is held or
 * ended, then the other one gets the sound, and never do two of them have it.
 *
 * With a leg a second one is approved beside one that is answered. ATA means
 * the one that rings, and the modem has one way for the sound: so ATA waits
 * until the service has held or ended the other one. AT+CHUP does not say which
 * one it ends; with two of them the service is told instead.
 *
 * Emergency calls are never made over IMS, and end every call that is. ATD
 * waits for none of that: the service is told to end a call with a leg, for
 * the reply to AT+CHLD would keep the command channel.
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
#define NUMBERS_LIMIT    3  /* the modem has the list */
#define SWITCH_LIMIT     20 /* the service gives the network 6 s for each of the two */
#define DTMF_LIMIT       10 /* and the length of the tones */
#define DTMF_MAX         32
#define LEFTOVER_LIMIT   3  /* until the modem has ended its part of a call that is over */
#define FIRST_INDEX      128
/* with a leg */
#define LEG_LIMIT        10  /* the service itself waits 3 s for the modem */
#define LEG_ANSWER_LIMIT 10  /* until "active" after ATA */
#define LEG_REPLY_LIMIT  60  /* a late reply must not be taken for the one to the next command */
#define ANNOUNCED_LIMIT  10  /* until "incoming" after +EAIC, the service waits 3.5 s for the answer */
/* an emergency call */
#define EMERGENCY_REPLY  300 /* ms for the reply to a command for the call that it ends */
#define EMERGENCY_AGAIN  500 /* ms until ATD once more, when the modem still had that call */
#define ECPI_SETUP         0
#define ECPI_ID_ASSIGNED   130
#define ECPI_DISCONNECTED  133

typedef enum {
    WAITS,
    SENT,
    LEG,
    DIALED,
    RINGING,
    ORPHANED,
    ACTIVE,
    CLOSING
} Stage;

/* ATA or a hangup for a call with a leg, on its way. It outlives the entry. */
typedef struct {
    MMBroadbandModemMtkEccci *modem;
    MMBaseCall               *call;
    GCancellable             *cancellable;
    GList                    *tasks; /* who waits for it */
    gboolean                  chup;  /* AT+CHUP, after which there is nothing else to try */
} Command;

typedef struct {
    MMImsCallsMtkEccci *owner;
    gchar               name[MM_IMS_CHANNEL_MTK_ECCCI_NAME_LEN + 1];
    MMBaseCall         *call;   /* NULL: the modem has not reported it yet, or CLOSING */
    gchar              *number; /* of the caller */
    gulong              state_id;
    Stage               stage;
    gboolean            leg;
    guint               id;     /* leg, incoming: as the modem has announced it, 0: not known */
    Command            *answer; /* leg */
    Command            *hangup; /* leg */
    gboolean            incoming;
    gboolean            held;   /* ACTIVE, without the sound */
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

/* Tones that are on their way */
typedef struct {
    MMImsCallsMtkEccci *owner;
    guint64             id;
    GTask              *task;
    guint               timer;
} Tones;

struct _MMImsCallsMtkEccci {
    MMBroadbandModemMtkEccci        *modem; /* not a reference */
    MMImsChannelMtkEccci            *channel;
    const MMImsCallsMtkEccciEvents  *events;
    gpointer                         user_data;
    GList                           *entries;
    GList                           *leftovers;
    GList                           *tones;
    GPtrArray                       *emergency; /* of the network */

    /* the switch that runs, one at a time; 0: none */
    guint64                          switch_id;
    guint                            switch_timer;
    GTask                           *switch_task; /* NULL: for an outgoing call that waits for it */
    /* the call that has its turn then: one to be dialed, or one with a leg that rings and gets switch_task */
    gchar                            switch_next[MM_IMS_CHANNEL_MTK_ECCCI_NAME_LEN + 1];
    gulong                           deleted_id;
    MMCallList                      *list; /* watched for deleted_id; a weak pointer, it holds the modem */

    gint64                           refused_until; /* g_get_monotonic_time() */
    gchar                           *refused;

    /* the last +EAIC nobody has claimed */
    guint                            announced_id;
    gchar                           *announced;
    gint64                           announced_until;

    /* commands for calls with a leg */
    GCancellable                    *commands;
    guint                            n_commands;
    guint                            cancel_id;
};

static GList *all; /* one for each SIM card */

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

/* self: NULL for a modem object without IMS */
static gboolean
is_emergency (MMBroadbandModemMtkEccci *modem,
              MMImsCallsMtkEccci       *self,
              const gchar              *number)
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
    for (i = 0; self && i < self->emergency->len; i++)
        if (g_str_equal (digits, g_ptr_array_index (self->emergency, i)))
            return TRUE;
    g_object_get (modem, MM_IFACE_MODEM_SIM, &sim, NULL);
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

static void
modem_call_cb (MMBaseCall *call,
               gpointer   *ctx)
{
    MMCallState  state = mm_base_call_get_state (call);
    Entry       *entry = find_call (ctx[0], call);

    if (call != ctx[1] && state != MM_CALL_STATE_TERMINATED && state != MM_CALL_STATE_UNKNOWN && !entry)
        ctx[2] = call;
}

/* A circuit switched call on this SIM card that is not the given one */
static gboolean
has_other_call (MMImsCallsMtkEccci *self,
                MMBaseCall         *call)
{
    MMCallList *list = peek_list (self);
    gpointer    ctx[3] = { self, call, NULL };

    if (list)
        mm_call_list_foreach (list, (MMCallListForeachFunc) modem_call_cb, ctx);
    return !!ctx[2];
}

/* A call with a leg */
static Entry *
find_with_leg (MMImsCallsMtkEccci *self)
{
    GList *l;

    for (l = self->entries; l; l = g_list_next (l))
        if (((Entry *) l->data)->leg)
            return l->data;
    return NULL;
}

/* Another call over IMS */
static gboolean
beside (MMImsCallsMtkEccci *self,
        Entry              *entry)
{
    GList *l;

    for (l = self->entries; l; l = g_list_next (l)) {
        Entry *other = l->data;

        if (other != entry && (other->call || other->leg) && other->stage != ORPHANED)
            return TRUE;
    }
    return FALSE;
}

/* The same on another SIM card */
static gboolean
others_over_ims (MMBroadbandModemMtkEccci *modem)
{
    GList *l;

    for (l = all; l; l = g_list_next (l))
        if (((MMImsCallsMtkEccci *) l->data)->modem != modem && beside (l->data, NULL))
            return TRUE;
    return FALSE;
}

/* The answered call that has the sound, or one on hold */
static Entry *
find_answered (MMImsCallsMtkEccci *self,
               gboolean            held)
{
    GList *l;

    for (l = self->entries; l; l = g_list_next (l)) {
        Entry *entry = l->data;

        if (entry->stage == ACTIVE && entry->call && entry->held == held)
            return entry;
    }
    return NULL;
}

/* Every call over IMS is answered: there is room for one more */
static gboolean
all_answered (MMImsCallsMtkEccci *self)
{
    GList *l;

    for (l = self->entries; l; l = g_list_next (l))
        if (((Entry *) l->data)->stage != ACTIVE)
            return FALSE;
    return TRUE;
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

gboolean
mm_ims_calls_mtk_eccci_follows_service (MMBroadbandModemMtkEccci *modem,
                                        MMBaseCall               *call)
{
    MMImsCallsMtkEccci *self = peek (modem);
    Entry              *entry = self ? find_call (self, call) : NULL;

    /* LEG: the reply to ATD can still come */
    return entry && !(entry->leg && entry->stage == LEG);
}

/*****************************************************************************/
/* Entries */

static void call_state_changed (Entry *entry);
static void hand_over          (Entry *entry, guint id);
static void answer_leg         (Entry *entry, GTask *task);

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
    gboolean            leg = entry->leg;

    self->entries = g_list_remove (self->entries, entry);
    set_timer (entry, 0, NULL);
    detach (entry);
    g_free (entry->number);
    g_free (entry);
    if (leg && !find_with_leg (self))
        self->events->sound_over (self->user_data);
}

/* A call that waits beside none any more just rings */
static void
ring_alone (MMImsCallsMtkEccci *self)
{
    GList *l;

    if (self->switch_id || find_answered (self, FALSE) || find_answered (self, TRUE))
        return;
    for (l = self->entries; l; l = g_list_next (l)) {
        Entry *entry = l->data;

        if ((entry->stage == RINGING || entry->stage == ORPHANED) && entry->call &&
            mm_base_call_get_state (entry->call) == MM_CALL_STATE_WAITING) {
            mm_base_call_change_state (entry->call, MM_CALL_STATE_RINGING_IN, MM_CALL_STATE_REASON_INCOMING_NEW);
            return;
        }
    }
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
    GList                 *answers = entry->answer ? g_steal_pointer (&entry->answer->tasks) : NULL;
    MMImsCallsMtkEccci    *self = entry->owner;

    if (entry->hangup)
        hangups = g_list_concat (hangups, g_steal_pointer (&entry->hangup->tasks));
    entry_free (entry);
    if (call)
        mm_base_call_change_state (call, MM_CALL_STATE_TERMINATED, reason);
    if (start)
        g_task_return_error (start, g_error_copy (error));
    return_tasks (&accepts, error);
    return_tasks (&answers, error);
    return_tasks (&hangups, NULL);
    ring_alone (self);
}

/*****************************************************************************/
/* Commands to the modem for a call with a leg */

static void
leg_command_ready (MMBaseModem  *modem,
                   GAsyncResult *res,
                   GTask        *task)
{
    MMImsCallsMtkEccci *self = peek (MM_BROADBAND_MODEM_MTK_ECCCI (modem));
    const gchar        *response;
    GError             *error = NULL;

    response = mm_base_modem_at_command_full_finish (modem, res, &error);
    if (self && self->n_commands)
        self->n_commands--;
    if (response && *response)
        error = g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "unhandled response '%s'", response);
    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

/* The callback gets a task with a boolean */
static void
leg_command (MMImsCallsMtkEccci  *self,
             const gchar         *cmd,
             GAsyncReadyCallback  callback,
             gpointer             user_data)
{
    MMPortSerialAt *port = mm_base_modem_peek_port_primary (MM_BASE_MODEM (self->modem));
    GTask          *task = g_task_new (self->modem, NULL, callback, user_data);

    if (!port) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_ABORTED, "the modem has gone");
        g_object_unref (task);
        return;
    }
    self->n_commands++;
    mm_base_modem_at_command_full (MM_BASE_MODEM (self->modem), MM_IFACE_PORT_AT (port), cmd, LEG_REPLY_LIMIT, FALSE, FALSE,
                                   self->commands, (GAsyncReadyCallback) leg_command_ready, task);
}

static Command *
command_new (Entry *entry,
             GTask *task)
{
    Command *command = g_new0 (Command, 1);

    command->modem = g_object_ref (entry->owner->modem);
    command->call = g_object_ref (entry->call);
    command->cancellable = g_object_ref (entry->owner->commands);
    command->tasks = task ? g_list_append (NULL, task) : NULL;
    return command;
}

/* Takes the error */
static void
command_over (Command *command,
              GError  *error)
{
    return_tasks (&command->tasks, error);
    g_clear_error (&error);
    g_object_unref (command->cancellable);
    g_object_unref (command->call);
    g_object_unref (command->modem);
    g_free (command);
}

static Entry *
command_entry (Command *command)
{
    MMImsCallsMtkEccci *self = peek (command->modem);

    return self ? find_call (self, command->call) : NULL;
}

static gboolean
commands_cancel_cb (MMImsCallsMtkEccci *self)
{
    g_autoptr(GCancellable) commands = g_steal_pointer (&self->commands);

    self->cancel_id = 0;
    self->commands = g_cancellable_new ();
    g_cancellable_cancel (commands);
    return G_SOURCE_REMOVE;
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
    leg_command (leftover->owner, cmd, NULL, NULL);
    leftover->timer = 0;
    leftover_free (leftover);
    return G_SOURCE_REMOVE;
}

static void
leftover_new (MMImsCallsMtkEccci *self,
              guint               id)
{
    Leftover *leftover;

    if (!id || id >= FIRST_INDEX || find_leftover (self, id))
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
    GTask        *start;  /* NULL: the client has its answer already */
    gchar        *number; /* NULL: as the client gave it */
    gboolean      again;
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

static void atd (Atd *atd);

static GList *redials; /* calls between two ATD */

static gboolean
atd_again_cb (Atd *ctx)
{
    g_autoptr(MMBaseModem) modem = NULL;

    redials = g_list_remove (redials, ctx->call);
    g_object_get (ctx->call, MM_BASE_CALL_MODEM, &modem, NULL);
    if (modem)
        mm_broadband_modem_mtk_eccci_calls_changed (MM_BROADBAND_MODEM_MTK_ECCCI (modem), FALSE);
    atd (ctx);
    return G_SOURCE_REMOVE;
}

static void
atd_ready (MMBaseCall   *call,
           GAsyncResult *res,
           Atd          *atd)
{
    g_autoptr(GError)  error = NULL;
    gboolean           ok = circuit_switched ()->start_finish (call, res, &error);
    MMCallStateReason  reason = MM_CALL_STATE_REASON_UNKNOWN;

    if (!ok && atd->again && mm_base_call_get_state (call) != MM_CALL_STATE_TERMINATED) {
        mm_obj_warn (call, "couldn't dial (%s), once more", error->message);
        atd->again = FALSE;
        redials = g_list_prepend (redials, call);
        g_timeout_add (EMERGENCY_AGAIN, (GSourceFunc) atd_again_cb, atd);
        return;
    }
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
    g_free (atd->number);
    g_free (atd);
}

static void
atd_number_ready (MMBaseModem  *modem,
                  GAsyncResult *res,
                  GTask        *task)
{
    const gchar *response;
    GError      *error = NULL;

    response = mm_base_modem_at_command_full_finish (modem, res, &error);
    if (response && *response)
        error = g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "unhandled response '%s'", response);
    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
atd (Atd *atd)
{
    g_autoptr(MMBaseModem)  modem = NULL;
    g_autofree gchar       *cmd = NULL;
    MMPortSerialAt         *port;

    g_object_get (atd->call, MM_BASE_CALL_MODEM, &modem, NULL);
    port = (atd->number && modem) ? mm_base_modem_peek_port_primary (modem) : NULL;
    if (!port) {
        circuit_switched ()->start (atd->call, atd->cancellable, (GAsyncReadyCallback) atd_ready, atd);
        return;
    }
    cmd = g_strdup_printf ("ATD%s;", atd->number);
    mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (port), cmd, 90, FALSE, FALSE, atd->cancellable,
                                   (GAsyncReadyCallback) atd_number_ready,
                                   g_task_new (atd->call, NULL, (GAsyncReadyCallback) atd_ready, atd));
}

gboolean
mm_ims_calls_mtk_eccci_redials (MMBroadbandModemMtkEccci *modem)
{
    GList *l;

    for (l = redials; l; l = g_list_next (l)) {
        g_autoptr(MMBaseModem) other = NULL;

        g_object_get (l->data, MM_BASE_CALL_MODEM, &other, NULL);
        if (other == MM_BASE_MODEM (modem))
            return TRUE;
    }
    return FALSE;
}

/* Takes the task. number: NULL: as the client gave it; again: once more when the modem refuses it */
static void
dial_circuit_switched (MMBroadbandModemMtkEccci *modem,
                       MMBaseCall               *call,
                       const gchar              *number,
                       GTask                    *start,
                       gboolean                  again)
{
    Atd *ctx = g_new0 (Atd, 1);

    mm_broadband_modem_mtk_eccci_calls_changed (modem, FALSE);
    mm_base_call_set_index (call, 0);
    if (mm_base_call_get_state (call) != MM_CALL_STATE_DIALING)
        mm_base_call_change_state (call, MM_CALL_STATE_DIALING, MM_CALL_STATE_REASON_OUTGOING_STARTED);
    ctx->call = g_object_ref (call);
    ctx->cancellable = g_cancellable_new ();
    ctx->start = start;
    ctx->number = g_strdup (number);
    ctx->again = again;
    ctx->state_id = g_signal_connect_swapped (call, "state-changed", G_CALLBACK (atd_state_changed), ctx);
    atd (ctx);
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
    dial_circuit_switched (self->modem, call, NULL, start, FALSE);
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
    guint                  leg = entry->id;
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
    else if (mm_base_call_get_index (call) >= FIRST_INDEX)
        mm_base_call_set_index (call, leg);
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

/* No word after ATD: the states of the modem count from here on, whichever way it took */
static gboolean
leg_limit_cb (Entry *entry)
{
    entry->timer = 0;
    mm_obj_warn (entry->owner->modem, "the IMS service says nothing about the call the modem dials");
    hand_over (entry, 0);
    return G_SOURCE_REMOVE;
}

/* The id the modem has for it, 0: not known. The object loses its index when it ends. */
static guint
leg_id (Entry *entry)
{
    guint index = entry->call ? mm_base_call_get_index (entry->call) : 0;

    return (index && index < FIRST_INDEX) ? index : entry->id;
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
    if (entry->leg) {
        /* hung up at the modem, or it refused: it will say when it is through */
        leftover_new (self, leg_id (entry));
        entry_over (entry, MM_CALL_STATE_REASON_TERMINATED);
        return;
    }
    if (entry->stage == ORPHANED || entry->stage == WAITS) {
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
    ring_alone (self);
}

static void
remember_refused (MMImsCallsMtkEccci *self,
                  Entry              *entry)
{
    g_free (self->refused);
    self->refused = g_strdup (entry->number);
    self->refused_until = g_get_monotonic_time () + SECOND_WAY_LIMIT * G_USEC_PER_SEC;
}

static void
tones_over (Tones    *tones,
            gboolean  ok)
{
    tones->owner->tones = g_list_remove (tones->owner->tones, tones);
    if (tones->timer)
        g_source_remove (tones->timer);
    if (ok)
        g_task_return_boolean (tones->task, TRUE);
    else
        g_task_return_new_error (tones->task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "the tones were not sent");
    g_object_unref (tones->task);
    g_free (tones);
}

/* The object that waited to be dialed after the switch, if there is one; its task is for the caller */
static GTask *
switch_over (MMImsCallsMtkEccci *self)
{
    self->switch_id = 0;
    if (self->switch_timer)
        g_source_remove (self->switch_timer);
    self->switch_timer = 0;
    return g_steal_pointer (&self->switch_task);
}

void
mm_ims_calls_mtk_eccci_lost (MMImsCallsMtkEccci *self)
{
    g_autoptr(GTask)  task = switch_over (self);
    GList            *list = NULL;
    GList            *l;

    if (task)
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_ABORTED, "the IMS service has gone");
    while (self->tones)
        tones_over (self->tones->data, FALSE);
    /* what was answered ends first: beside it nothing can go another way */
    for (l = self->entries; l; l = g_list_next (l))
        list = ((Entry *) l->data)->stage == ACTIVE ? g_list_prepend (list, l->data) : g_list_append (list, l->data);
    for (l = list; l; l = g_list_next (l)) {
        Entry *entry = l->data;

        if (!g_list_find (self->entries, entry))
            continue;
        if (!entry->call) {
            entry_over (entry, MM_CALL_STATE_REASON_UNKNOWN);
            continue;
        }
        if (entry->leg) {
            /* the modem has it, and will say when it ends */
            hand_over (entry, 0);
            continue;
        }
        switch (entry->stage) {
        case WAITS:
            fall_back (entry, "the IMS service has gone");
            break;
        case SENT:
            if (entry->hangups)
                entry_over (entry, MM_CALL_STATE_REASON_TERMINATED);
            else
                fall_back (entry, "the IMS service has gone");
            break;
        case RINGING:
            if (entry->hangups)
                entry_over (entry, MM_CALL_STATE_REASON_TERMINATED);
            else
                orphan (entry);
            break;
        case DIALED:
        case ACTIVE:
            /* Whether it reached the other side is not known: not dialed again */
            entry_over (entry, entry->hangups ? MM_CALL_STATE_REASON_TERMINATED : MM_CALL_STATE_REASON_ERROR);
            break;
        case LEG: /* above */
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
    guint               id;     /* 0: the number tells */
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
        !find_call (ctx->self, call) &&
        (ctx->id ? ctx->id == mm_base_call_get_index (call) : same_caller (mm_base_call_get_number (call), ctx->number)))
        ctx->found = call;
}

/* One of the modem that rings */
static MMBaseCall *
find_caller (MMImsCallsMtkEccci *self,
             guint               id,
             const gchar        *number)
{
    MMCallList        *list = peek_list (self);
    FindCallerContext  ctx = { self, id, number, NULL };

    if (list)
        mm_call_list_foreach (list, (MMCallListForeachFunc) find_caller_cb, &ctx);
    return ctx.found;
}

/* The id of the +EAIC that belongs to "incoming", 0: none */
static guint
claim_announced (MMImsCallsMtkEccci *self,
                 const gchar        *number)
{
    guint id = self->announced_id;

    if (!id || g_get_monotonic_time () >= self->announced_until || !same_caller (self->announced, number))
        return 0;
    self->announced_id = 0;
    return id;
}

static gboolean
has_id (MMImsCallsMtkEccci *self,
        guint               id)
{
    MMCallList *list = peek_list (self);
    MMBaseCall *call = (list && id) ? mm_call_list_get_call_by_index (list, (guint8) id) : NULL;

    return call && mm_base_call_get_state (call) != MM_CALL_STATE_TERMINATED;
}

/* The service has announced a call, and the modem does not ring */
static gboolean
unreported_cb (Entry *entry)
{
    entry->timer = 0;
    mm_obj_warn (entry->owner->modem, "a call over IMS does not ring at the modem");
    entry_over (entry, MM_CALL_STATE_REASON_ERROR);
    return G_SOURCE_REMOVE;
}

/* The caller did not wait for the second way and calls anew */
static gboolean
again (MMImsCallsMtkEccci             *self,
       const MMImsChannelMtkEccciCall *word,
       guint                           id)
{
    GList *l;

    for (l = self->entries; l; l = g_list_next (l)) {
        Entry *entry = l->data;

        if (entry->stage != ORPHANED || !same_caller (entry->number, word->number))
            continue;
        g_strlcpy (entry->name, word->call, sizeof (entry->name));
        entry->stage = RINGING;
        set_timer (entry, 0, NULL);
        if (word->leg) {
            /* accepted already: answered when it rings at the modem, see bind_leg() */
            entry->leg = TRUE;
            entry->id = id;
            set_timer (entry, ANNOUNCED_LIMIT, (GSourceFunc) unreported_cb);
            return TRUE;
        }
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
    gboolean      waiting;
    guint         id;
    static guint  last;

    if (find_name (self, word->call))
        return;
    if (word->leg) {
        id = claim_announced (self, word->number);
        /* it rings at the modem already: that call is the object */
        call = (!id || has_id (self, id)) ? find_caller (self, id, word->number) : NULL;
        if (call || !again (self, word, id)) {
            entry = entry_new (self, word->call, RINGING);
            entry->leg = TRUE;
            entry->id = id;
            entry->incoming = TRUE;
            entry->number = g_strdup (word->number);
            if (call)
                attach (entry, call);
            else
                set_timer (entry, ANNOUNCED_LIMIT, (GSourceFunc) unreported_cb);
        }
        self->events->needs_sound (self->user_data);
        return;
    }
    call = find_caller (self, 0, word->number);
    if (again (self, word, 0))
        return;
    if (call || !self->events->wanted (self->user_data)) {
        mm_obj_info (self->modem, "a call over IMS is refused: %s", call ? "it is here already" : "not wanted");
        mm_ims_channel_mtk_eccci_hangup (self->channel, word->call, "other-way");
        return;
    }
    if (has_other_call (self, NULL) || find_with_leg (self) || !all_answered (self) || self->events->others_busy (self->user_data)) {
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
    waiting = !!self->entries;
    info.state = waiting ? MM_CALL_STATE_WAITING : MM_CALL_STATE_RINGING_IN;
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
    mm_obj_info (call, "incoming call over IMS%s", waiting ? ", it waits" : "");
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
                                  const gchar              *number,
                                  gboolean                  over_ims)
{
    MMImsCallsMtkEccci *self = peek (modem);
    Leftover           *leftover;
    Entry              *entry;
    GList              *l;

    if (others_over_ims (modem)) {
        mm_obj_info (modem, "call %u is refused: there is one over IMS on the other SIM card", id);
        return TRUE;
    }
    if (!self)
        return FALSE;
    /* the id is free again */
    if ((leftover = find_leftover (self, id)))
        leftover_free (leftover);
    for (l = self->entries; l; l = g_list_next (l)) {
        entry = l->data;
        if (entry->leg && !entry->call && entry->incoming && !entry->id && same_caller (entry->number, number)) {
            /* the word was faster */
            entry->id = id;
            return FALSE;
        }
    }
    if (find_with_leg (self) && (self->entries->next || !all_answered (self) || self->switch_id)) {
        mm_obj_info (modem, "call %u is refused: %s", id,
                     self->entries->next ? "there are two over IMS" : "the one over IMS is still being set up");
        return TRUE;
    }
    if (over_ims && self->events->others_busy (self->user_data)) {
        mm_obj_info (modem, "call %u over IMS is refused: there is one on the other SIM card", id);
        return TRUE;
    }
    /* over IMS it is a new one */
    if (!over_ims && g_get_monotonic_time () < self->refused_until && same_caller (self->refused, number)) {
        mm_obj_info (modem, "call %u is the one that was refused over IMS", id);
        return TRUE;
    }
    /* the modem does not know that there is a call, and could not hold it */
    for (l = (number && *number) ? self->entries : NULL; l; l = g_list_next (l)) {
        entry = l->data;
        if (entry->call && !entry->leg && entry->stage != ORPHANED && !same_caller (entry->number, number)) {
            mm_obj_info (modem, "call %u is refused: there is one over IMS", id);
            return TRUE;
        }
    }
    self->announced_id = id;
    self->announced_until = g_get_monotonic_time () + ANNOUNCED_LIMIT * G_USEC_PER_SEC;
    g_free (self->announced);
    self->announced = g_strdup (number);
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
            entry->id = id;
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

        if (entry->leg && leg_id (entry) == id)
            return entry;
    }
    return NULL;
}

/* An incoming call with a leg rings at the modem, and its object is here already: it came another way before */
static void
bind_leg (MMImsCallsMtkEccci *self,
          guint               id,
          const gchar        *number)
{
    GList *l;

    for (l = self->entries; l; l = g_list_next (l)) {
        Entry *entry = l->data;
        GList *accepts;

        if (!entry->leg || !entry->incoming || !entry->call || mm_base_call_get_index (entry->call) < FIRST_INDEX ||
            (entry->id ? entry->id != id : !same_caller (entry->number, number)))
            continue;
        entry->id = id;
        mm_base_call_set_index (entry->call, id);
        set_timer (entry, 0, NULL);
        for (accepts = g_steal_pointer (&entry->accepts); accepts; accepts = g_list_delete_link (accepts, accepts))
            answer_leg (entry, accepts->data);
        return;
    }
}

gboolean
mm_ims_calls_mtk_eccci_progress (MMBroadbandModemMtkEccci *modem,
                                 guint                     id,
                                 guint                     type,
                                 gboolean                  incoming_call,
                                 const gchar              *number,
                                 MMCallStateReason         reason)
{
    MMImsCallsMtkEccci *self = peek (modem);
    Leftover           *leftover;
    Entry              *entry;

    if (!self)
        return FALSE;
    if ((leftover = find_leftover (self, id))) {
        gboolean reused = type == ECPI_ID_ASSIGNED && !incoming_call;

        if (type == ECPI_DISCONNECTED || reused)
            leftover_free (leftover);
        if (!reused)
            return TRUE;
    }
    if (!self->entries)
        return FALSE;
    if (type == ECPI_SETUP && incoming_call) {
        bind_leg (self, id, number);
        try_adopt (self, id, number);
        return FALSE;
    }
    if (type == ECPI_ID_ASSIGNED && !incoming_call)
        return take_leg_id (self, id);
    entry = find_leg (self, id);
    if (!entry)
        return FALSE;
    if (type == ECPI_DISCONNECTED)
        entry_over (entry, reason);
    return TRUE;
}

gboolean
mm_ims_calls_mtk_eccci_is_over (MMBroadbandModemMtkEccci *modem,
                                guint                     id)
{
    MMImsCallsMtkEccci *self = peek (modem);

    return self && find_leftover (self, id);
}

void
mm_ims_calls_mtk_eccci_reported (MMBroadbandModemMtkEccci *modem)
{
    MMImsCallsMtkEccci *self = peek (modem);
    GList              *l;

    for (l = self ? self->entries : NULL; l; l = g_list_next (l)) {
        Entry      *entry = l->data;
        MMBaseCall *call;

        if (entry->leg && !entry->call && entry->stage != CLOSING && (call = find_caller (self, entry->id, entry->number))) {
            set_timer (entry, 0, NULL);
            attach (entry, call);
        }
    }
}

gboolean
mm_ims_calls_mtk_eccci_has_leg (MMBroadbandModemMtkEccci *modem)
{
    MMImsCallsMtkEccci *self = peek (modem);

    return self && find_with_leg (self);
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
    mm_ims_calls_mtk_eccci_reported (modem);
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

    if (entry->leg) {
        /* the modem hears of the end from the owner of its media */
        leftover_new (self, leg_id (entry));
        if (word->retry && entry->stage == RINGING && entry->call && !entry->hangup && !entry->hangups && !beside (self, entry)) {
            /* the caller comes circuit switched next, then it goes on as a call without a leg */
            mm_obj_info (entry->call, "ended over IMS (%s): waiting for it to come circuit switched", word->reason);
            entry->leg = FALSE;
            entry->id = 0;
            set_free_index (entry->call);
            mm_broadband_modem_mtk_eccci_calls_changed (self->modem, FALSE);
            orphan (entry);
            return;
        }
        entry_over (entry, end_reason (word->reason));
        return;
    }
    if (entry->call && word->retry && !entry->leg && !entry->hangups && !beside (self, entry)) {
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
    g_autofree gchar *number = NULL;
    Entry            *entry;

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
        set_timer (entry, LEG_LIMIT, (GSourceFunc) leg_limit_cb);
        number = plain_number (mm_base_call_get_number (entry->call));
        dial_circuit_switched (self->modem, entry->call, number, g_steal_pointer (&entry->start), FALSE);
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
        if (entry->leg)
            self->events->needs_sound (self->user_data);
    } else if (g_str_equal (word->state, "active")) {
        if (!entry->call)
            return;
        if (entry->stage == ACTIVE) {
            if (entry->held && !entry->hangups && !entry->hangup)
                mm_base_call_change_state (entry->call, MM_CALL_STATE_ACTIVE, MM_CALL_STATE_REASON_UNKNOWN);
            entry->held = FALSE;
            return;
        }
        if (entry->stage != DIALED && entry->stage != RINGING)
            return;
        entry->stage = ACTIVE;
        if (entry->leg)
            self->events->needs_sound (self->user_data);
        if (entry->hangups || entry->hangup)
            return;
        set_timer (entry, 0, NULL);
        mm_base_call_change_state (entry->call, MM_CALL_STATE_ACTIVE, MM_CALL_STATE_REASON_ACCEPTED);
        return_tasks (&entry->accepts, NULL);
        if (entry->answer)
            return_tasks (&entry->answer->tasks, NULL);
    } else if (g_str_equal (word->state, "held")) {
        if (entry->stage != ACTIVE || !entry->call)
            return;
        entry->held = TRUE;
        if (!entry->hangups && !entry->hangup)
            mm_base_call_change_state (entry->call, MM_CALL_STATE_HELD, MM_CALL_STATE_REASON_UNKNOWN);
    }
}

/*****************************************************************************/
/* A call with a leg: the modem asks the service */

static void
answer_ready (MMBroadbandModemMtkEccci *modem,
              GAsyncResult             *res,
              Command                  *command)
{
    GError *error = NULL;
    Entry  *entry = command_entry (command);

    g_task_propagate_boolean (G_TASK (res), &error);
    if (entry && entry->answer == command)
        entry->answer = NULL;
    if (entry && entry->stage == ORPHANED) {
        /* it comes another way and is accepted there */
        entry->accepts = g_list_concat (entry->accepts, g_steal_pointer (&command->tasks));
        g_clear_error (&error);
    } else if (error && command->tasks)
        mm_obj_warn (command->call, "couldn't accept call: %s", error->message);
    command_over (command, error);
}

/* Takes the task */
static void
answer_leg (Entry *entry,
            GTask *task)
{
    if (entry->answer) {
        entry->answer->tasks = g_list_append (entry->answer->tasks, task);
        return;
    }
    entry->answer = command_new (entry, task);
    set_timer (entry, LEG_ANSWER_LIMIT, (GSourceFunc) limit_cb);
    leg_command (entry->owner, "ATA", (GAsyncReadyCallback) answer_ready, entry->answer);
}

static gboolean
only_leg (Entry *entry)
{
    GList *l;

    for (l = entry->owner->entries; l; l = g_list_next (l))
        if (l->data != entry && ((Entry *) l->data)->leg)
            return FALSE;
    return TRUE;
}

/* Over the service, which ends the part of the modem as well. Takes the tasks. */
static void
hang_up_by_service (Entry *entry,
                    GList *tasks)
{
    gboolean first = !entry->hangups;

    entry->hangups = g_list_concat (entry->hangups, tasks);
    if (!first)
        return;
    set_timer (entry, HANGUP_LIMIT, (GSourceFunc) limit_cb);
    mm_ims_channel_mtk_eccci_hangup (entry->owner->channel, entry->name, NULL);
}

static void
hang_up_leg_ready (MMBroadbandModemMtkEccci *modem,
                   GAsyncResult             *res,
                   Command                  *command)
{
    GError *error = NULL;
    Entry  *entry = command_entry (command);

    g_task_propagate_boolean (G_TASK (res), &error);
    if (error && entry && entry->hangup == command && command->tasks &&
        !g_error_matches (error, MM_SERIAL_ERROR, MM_SERIAL_ERROR_RESPONSE_TIMEOUT) &&
        !g_cancellable_is_cancelled (command->cancellable) && !command->chup) {
        mm_obj_info (command->call, "hanging up refused (%s), trying another way", error->message);
        g_error_free (error);
        if (!only_leg (entry)) {
            entry->hangup = NULL;
            hang_up_by_service (entry, g_steal_pointer (&command->tasks));
            command_over (command, NULL);
            return;
        }
        command->chup = TRUE;
        leg_command (entry->owner, "+CHUP", (GAsyncReadyCallback) hang_up_leg_ready, command);
        return;
    }
    if (entry && entry->hangup == command)
        entry->hangup = NULL;
    /* the client is told, and that ends the object: call_state_changed() */
    command_over (command, error);
}

/* Takes the task */
static void
hang_up_leg (Entry *entry,
             GTask *task)
{
    guint             id = leg_id (entry);
    g_autofree gchar *cmd = id ? g_strdup_printf ("+CHLD=1%u", id) : g_strdup ("+CHUP");

    if (entry->hangup) {
        entry->hangup->tasks = g_list_append (entry->hangup->tasks, task);
        return;
    }
    if (entry->incoming && entry->stage == RINGING)
        remember_refused (entry->owner, entry);
    if (entry->hangups || (!id && !only_leg (entry))) {
        hang_up_by_service (entry, g_list_append (NULL, task));
        return;
    }
    set_timer (entry, 0, NULL);
    entry->hangup = command_new (entry, task);
    entry->hangup->chup = !id;
    leg_command (entry->owner, cmd, (GAsyncReadyCallback) hang_up_leg_ready, entry->hangup);
}

/*****************************************************************************/
/* What the clients want */

/* One at a time, see mm_ims_calls_mtk_eccci_done() */
static gboolean
switch_limit_cb (MMImsCallsMtkEccci *self)
{
    self->switch_timer = 0;
    mm_obj_warn (self->modem, "the IMS service does not answer for a switch");
    mm_ims_channel_mtk_eccci_drop (self->channel);
    return G_SOURCE_REMOVE;
}

static guint64
next_id (void)
{
    static guint64 last;

    return ++last;
}

/* Takes the task, which is NULL when it is for a call "next" that is to be dialed */
static void
switch_calls (MMImsCallsMtkEccci *self,
              Entry              *from,
              Entry              *to,
              gboolean            end,
              GTask              *task,
              Entry              *next)
{
    self->switch_id = next_id ();
    self->switch_task = task;
    g_strlcpy (self->switch_next, next ? next->name : "", sizeof (self->switch_next));
    self->switch_timer = g_timeout_add_seconds (SWITCH_LIMIT, (GSourceFunc) switch_limit_cb, self);
    mm_ims_channel_mtk_eccci_switch (self->channel, self->switch_id, from ? from->name : NULL, to ? to->name : NULL, end);
}

/* For an emergency call: nothing here waits. TRUE: there was one the modem has a part in. */
static gboolean
hang_up_everywhere (void)
{
    gboolean  any = FALSE;
    GList    *l;

    for (l = all; l; l = g_list_next (l)) {
        MMImsCallsMtkEccci *self = l->data;
        Entry              *entry;
        GList              *m;

        while ((entry = find_with_leg (self))) {
            any = TRUE;
            mm_ims_channel_mtk_eccci_hangup (self->channel, entry->name, NULL);
            /* a channel that broke with it has handed them over */
            if ((entry = find_with_leg (self))) {
                leftover_new (self, leg_id (entry));
                entry_over (entry, MM_CALL_STATE_REASON_TERMINATED);
            }
        }
        /* no command for them now: the id could be the one of the emergency call */
        for (m = self->leftovers; m; m = g_list_next (m)) {
            Leftover *leftover = m->data;

            if (leftover->timer)
                g_source_remove (leftover->timer);
            leftover->timer = 0;
        }
        if (self->n_commands && !self->cancel_id)
            self->cancel_id = g_timeout_add (EMERGENCY_REPLY, (GSourceFunc) commands_cancel_cb, self);
        mm_ims_calls_mtk_eccci_hangup_all (self->modem);
    }
    return any;
}

/* Not over IMS, and beside another call over IMS not at all */
static void
other_way (Entry       *entry,
           const gchar *why)
{
    if (!beside (entry->owner, entry)) {
        fall_back (entry, why);
        return;
    }
    mm_obj_warn (entry->call, "not dialed: %s", why);
    entry_over (entry, MM_CALL_STATE_REASON_ERROR);
}

typedef struct {
    MMBroadbandModemMtkEccci *modem;
    gchar                    *name;
} NumbersContext;

static void
numbers_ready (MMBaseModem    *modem,
               GAsyncResult   *res,
               NumbersContext *ctx)
{
    g_autoptr(GError)      error = NULL;
    g_autofree gchar      *number = NULL;
    MMImsCallsMtkEccci    *self = peek (ctx->modem);
    Entry                 *entry = self ? find_name (self, ctx->name) : NULL;
    gboolean               ok = !!mm_base_modem_at_command_finish (modem, res, &error);

    g_object_unref (ctx->modem);
    g_free (ctx->name);
    g_free (ctx);
    if (!entry || entry->stage != WAITS)
        return;
    if (!ok)
        other_way (entry, "the modem does not tell the emergency numbers of the network");
    else if (is_emergency (self->modem, self, mm_base_call_get_number (entry->call))) {
        g_autoptr(MMBaseCall)  call = g_object_ref (entry->call);
        GTask                 *start = g_steal_pointer (&entry->start);

        mm_obj_msg (call, "an emergency number of the network: dialing circuit switched");
        entry_free (entry);
        dial_circuit_switched (self->modem, call, NULL, start, hang_up_everywhere ());
    } else if (!self->events->can_dial (self->user_data))
        other_way (entry, "the IMS service cannot make calls any more");
    else {
        entry->stage = SENT;
        number = plain_number (mm_base_call_get_number (entry->call));
        set_timer (entry, FIRST_WORD_LIMIT, (GSourceFunc) limit_cb);
        mm_obj_info (entry->call, "dialing over IMS");
        /* a channel that is gone by now is told as lost, and that dials circuit switched */
        mm_ims_channel_mtk_eccci_dial (self->channel, entry->name, number);
    }
}

/* The modem keeps the list of the network and prints it when asked: the lines come as +CEN1 and +CEN2, before the OK.
 * With AT+CEN=1 it would print them at every change too, and wake the sleeping phone. */
static void
ask_numbers (Entry *entry)
{
    NumbersContext *ctx = g_new0 (NumbersContext, 1);

    ctx->modem = g_object_ref (entry->owner->modem);
    ctx->name = g_strdup (entry->name);
    mm_base_modem_at_command (MM_BASE_MODEM (ctx->modem), "+CEN?", NUMBERS_LIMIT, FALSE,
                              (GAsyncReadyCallback) numbers_ready, ctx);
}

void
mm_ims_calls_mtk_eccci_done (MMImsCallsMtkEccci *self,
                             guint64             id,
                             gboolean            ok)
{
    g_autoptr(GTask)  task = NULL;
    Entry            *next;
    GList            *l;

    if (!id || id != self->switch_id) {
        for (l = self->tones; l; l = g_list_next (l)) {
            if (((Tones *) l->data)->id == id) {
                tones_over (l->data, ok);
                return;
            }
        }
        return;
    }
    task = switch_over (self);
    next = *self->switch_next ? find_name (self, self->switch_next) : NULL;
    /* the other side may have ended the active one meanwhile, then there is nothing to hold */
    ok = ok || (*self->switch_next && !find_answered (self, FALSE));
    if (task && *self->switch_next) {
        Entry *held = find_answered (self, TRUE);

        if (ok && next && next->stage == RINGING && next->call && !next->hangup && !next->hangups) {
            answer_leg (next, g_steal_pointer (&task));
            return;
        }
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 ok ? "the call that waited has ended" : "the active call could not be held");
        /* the caller has given up: back to the other one */
        if (ok && held && !find_answered (self, FALSE))
            switch_calls (self, NULL, held, FALSE, NULL, NULL);
    } else if (task && ok)
        g_task_return_boolean (task, TRUE);
    else if (task)
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "the call could not be held, or the other one has ended");
    else if (next && next->stage == WAITS) {
        if (ok)
            ask_numbers (next);
        else
            other_way (next, "the active call could not be held");
    }
    ring_alone (self);
}

/* The one that rings, once the active one is held or ended. Takes the task. */
static void
answer_beside (Entry    *rings,
               Entry    *active,
               gboolean  hangup,
               GTask    *task)
{
    MMImsCallsMtkEccci *self = rings->owner;

    if (rings->leg) {
        if (active)
            switch_calls (self, active, NULL, hangup, task, rings);
        else
            answer_leg (rings, task);
        return;
    }
    if (active) {
        switch_calls (self, active, rings, hangup, task, NULL);
        return;
    }
    rings->accepts = g_list_append (rings->accepts, task);
    if (rings->stage == RINGING && !rings->accepts->next && !rings->hangups) {
        set_timer (rings, ANSWER_LIMIT, (GSourceFunc) limit_cb);
        mm_ims_channel_mtk_eccci_accept (self->channel, rings->name);
    }
}

gboolean
mm_ims_calls_mtk_eccci_switch (MMBroadbandModemMtkEccci *modem,
                               gboolean                  hangup,
                               GAsyncReadyCallback       callback,
                               gpointer                  user_data)
{
    MMImsCallsMtkEccci *self = peek (modem);
    Entry              *active;
    Entry              *held;
    Entry              *rings = NULL;
    const gchar        *why = NULL;
    gboolean            any = FALSE;
    gboolean            busy;
    GTask              *task;
    GList              *l;

    if (!self)
        return FALSE;
    busy = !!self->switch_id;
    active = find_answered (self, FALSE);
    held = find_answered (self, TRUE);
    for (l = self->entries; l; l = g_list_next (l)) {
        Entry *entry = l->data;

        if (!entry->call)
            continue;
        any = TRUE;
        busy = busy || (entry->leg && (entry->hangup || entry->hangups));
        if (entry->stage == RINGING || entry->stage == ORPHANED)
            rings = entry;
        else if (entry->stage != ACTIVE)
            why = "a call is still being set up";
    }
    if (!any)
        return FALSE;
    if (has_other_call (self, NULL))
        why = "one of the calls is not over IMS";
    else if (active && held && rings && !hangup)
        why = "there is a held call already";
    if (why) {
        g_task_report_new_error (modem, callback, user_data, mm_ims_calls_mtk_eccci_switch, MM_CORE_ERROR,
                                 MM_CORE_ERROR_WRONG_STATE, "%s", why);
        return TRUE;
    }
    if (busy) {
        g_task_report_new_error (modem, callback, user_data, mm_ims_calls_mtk_eccci_switch, MM_CORE_ERROR,
                                 MM_CORE_ERROR_IN_PROGRESS, "another command for the calls is under way");
        return TRUE;
    }
    task = g_task_new (modem, NULL, callback, user_data);
    if (rings)
        answer_beside (rings, active, hangup, task);
    else if (hangup && active && active->leg && !held)
        hang_up_leg (active, task);
    else
        switch_calls (self, active, held, hangup && active, task, NULL);
    return TRUE;
}

static gboolean
tones_limit_cb (Tones *tones)
{
    tones->timer = 0;
    tones_over (tones, FALSE);
    return G_SOURCE_REMOVE;
}

gboolean
mm_ims_calls_mtk_eccci_dtmf (MMBroadbandModemMtkEccci *modem,
                             MMBaseCall               *call,
                             const gchar              *digits,
                             GAsyncReadyCallback       callback,
                             gpointer                  user_data)
{
    MMImsCallsMtkEccci *self = peek (modem);
    Entry              *entry = self ? find_call (self, call) : NULL;
    g_autofree gchar   *upper = digits ? g_ascii_strup (digits, -1) : g_strdup ("");
    gsize               len = strlen (upper);
    Tones              *tones;

    if (!entry || (entry->leg && entry->stage == ACTIVE && !entry->held))
        return FALSE;
    if (!len || len > DTMF_MAX || strspn (upper, "0123456789*#ABCD") != len) {
        g_task_report_new_error (call, callback, user_data, mm_ims_calls_mtk_eccci_dtmf, MM_CORE_ERROR,
                                 MM_CORE_ERROR_INVALID_ARGS, "no tones for this, or too many at once");
        return TRUE;
    }
    if (entry->stage != ACTIVE || entry->held) {
        g_task_report_new_error (call, callback, user_data, mm_ims_calls_mtk_eccci_dtmf, MM_CORE_ERROR,
                                 MM_CORE_ERROR_WRONG_STATE, "the call is not active");
        return TRUE;
    }
    tones = g_new0 (Tones, 1);
    tones->owner = self;
    tones->id = next_id ();
    tones->task = g_task_new (call, NULL, callback, user_data);
    tones->timer = g_timeout_add_seconds (DTMF_LIMIT + len / 2, (GSourceFunc) tones_limit_cb, tones);
    self->tones = g_list_append (self->tones, tones);
    mm_ims_channel_mtk_eccci_dtmf (self->channel, tones->id, entry->name, upper);
    return TRUE;
}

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
    Entry              *active;
    const gchar        *why = NULL;

    if (is_emergency (modem, self, dialled)) {
        if (!hang_up_everywhere ())
            return FALSE;
        dial_circuit_switched (modem, call, NULL, g_task_new (call, NULL, callback, user_data), TRUE);
        return TRUE;
    }
    number = plain_number (dialled);
    /* the modem would make it beside the one it does not know */
    if (others_over_ims (modem))
        why = "there is a call over IMS on the other SIM card";
    else if (self && beside (self, NULL)) {
        if (!all_answered (self) || self->switch_id)
            why = "another call is still being set up";
        else if (find_answered (self, FALSE) && find_answered (self, TRUE))
            why = "there are two calls already";
        else if (has_other_call (self, call) || !number || strlen (number) < 4 ||
                 self->events->others_busy (self->user_data) || !self->events->can_dial (self->user_data))
            why = "it cannot go over IMS, as the other one does";
    } else if (!self || !number || strlen (number) < 4 || self->entries || has_other_call (self, call) ||
               self->events->others_busy (self->user_data) || !self->events->can_dial (self->user_data))
        return FALSE;
    if (why) {
        g_task_report_new_error (call, callback, user_data, mm_ims_calls_mtk_eccci_start, MM_CORE_ERROR,
                                 MM_CORE_ERROR_WRONG_STATE, "no second call: %s", why);
        return TRUE;
    }

    name = g_strdup_printf ("m%u", ++last);
    active = find_answered (self, FALSE);
    entry = entry_new (self, name, WAITS);
    entry->start = g_task_new (call, NULL, callback, user_data);
    attach (entry, call);
    set_free_index (call);
    if (active) {
        mm_obj_info (call, "the active call is held first");
        switch_calls (self, active, NULL, FALSE, NULL, entry);
    } else
        ask_numbers (entry);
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

    if (!entry)
        return FALSE;
    if (entry->leg && mm_base_call_get_index (call) < FIRST_INDEX) {
        /* the only one with the sound: beside another one it waits, and is answered by mm_ims_calls_mtk_eccci_switch() */
        answer_leg (entry, g_task_new (call, NULL, callback, user_data));
        return TRUE;
    }
    first = !entry->accepts;
    entry->accepts = g_list_append (entry->accepts, g_task_new (call, NULL, callback, user_data));
    if (first && entry->stage == RINGING && !entry->hangups && !entry->leg) {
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
    if (entry->stage == ORPHANED || entry->stage == WAITS) {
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

    if (!entry)
        return FALSE;
    if (entry->leg)
        hang_up_leg (entry, g_task_new (call, NULL, callback, user_data));
    else
        hang_up (entry, g_task_new (call, NULL, callback, user_data));
    return TRUE;
}

gboolean
mm_ims_calls_mtk_eccci_hangup_leg (MMBroadbandModemMtkEccci *modem,
                                   GAsyncReadyCallback       callback,
                                   gpointer                  user_data)
{
    MMImsCallsMtkEccci *self = peek (modem);
    Entry              *last = NULL;
    g_autoptr(GList)    list = self ? g_list_copy (self->entries) : NULL;
    GList              *l;

    /* the commands go out one after the other: the reply to the last one is that for all */
    for (l = list; l; l = g_list_next (l)) {
        Entry *entry = l->data;

        if (!entry->leg || !entry->call)
            continue;
        if (last)
            hang_up_leg (last, g_task_new (modem, NULL, NULL, NULL));
        last = entry;
    }
    if (!last)
        return FALSE;
    hang_up_leg (last, g_task_new (modem, NULL, callback, user_data));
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
    self->commands = g_cancellable_new ();
    g_object_set_qdata (G_OBJECT (modem), calls_quark (), self);
    all = g_list_append (all, self);
    return self;
}

void
mm_ims_calls_mtk_eccci_free (MMImsCallsMtkEccci *self)
{
    g_autoptr(GTask) task = switch_over (self);

    all = g_list_remove (all, self);
    g_object_set_qdata (G_OBJECT (self->modem), calls_quark (), NULL);
    if (task)
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_ABORTED, "the modem has gone");
    while (self->tones)
        tones_over (self->tones->data, FALSE);
    while (self->entries)
        entry_over (self->entries->data, MM_CALL_STATE_REASON_UNKNOWN);
    while (self->leftovers)
        leftover_free (self->leftovers->data);
    watch_list (self, NULL);
    if (self->cancel_id)
        g_source_remove (self->cancel_id);
    g_object_unref (self->commands);
    g_free (self->announced);
    g_ptr_array_unref (self->emergency);
    g_free (self->refused);
    g_free (self);
}
