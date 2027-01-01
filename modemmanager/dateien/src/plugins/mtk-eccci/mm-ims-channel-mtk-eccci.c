/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The messages to and from the IMS service (imsd), on the socket sim<slot>; how
 * they are carried is in mm-ims-channel.c.
 *
 *   from the service  hello
 *                     aka         id app=usim|isim rand autn
 *                     net         id
 *                     status      registration voice reason until
 *                     stopped
 *   to the service    hello
 *                     refuse      reason
 *                     session     imsi mcc mnc [imei] app dev address pcscf
 *                                 [emergency] service [ebi] [access]
 *                                 [plmn tac cell]
 *                     net         id service [ebi] [voice-ebi] [access]
 *                                 [plmn tac cell]
 *                     aka-result  id result [res ck ik | auts]
 *                     stop        reason network limit
 *
 * Calls are an extension: a side that has it says calls=1 in its hello, and
 * these messages go out only when both did. One that does not know the key
 * passes over it, and everything is as without calls.
 *
 *   from the service  calls       ready=yes|no
 *                     call        call state [leg] [number] [reason retry]
 *                     done        id ok=yes|no
 *   to the service    dial        call number
 *                     accept      call
 *                     hangup      call [reason=busy|other-way]
 *                     switch      id [from] [to] end=yes|no
 *                     dtmf        id call digits
 *
 *   state  leg       ATD is to be given to the modem now
 *          dialing   the INVITE goes out next
 *          ringing
 *          incoming  leg=yes: the modem reports this call, too
 *          active    for an incoming call before its 200 OK goes out; also
 *                    when it is off hold again
 *          held
 *          moved     goes on circuit switched
 *          ended     retry=cs: the network has no such call, it can be made
 *                    circuit switched
 *
 * A call the modem reports, too ("leg"), has its context and its sound there.
 * The client answers and ends it at the modem (ATA, AT+CHLD=1<id>), so there
 * is no accept, hangup or dtmf for it, but switch as for others. One
 * exception: hangup ends it for an emergency call, which cannot wait for the
 * reply of the modem. ebi and voice-ebi are the EPS bearer identities of the
 * bearer and of the dedicated one for the sound; no key: there is none.
 *
 * switch holds the call "from", or ends it, and only then answers or resumes
 * the call "to". The words about both come before its "done".
 *
 * What cannot be taken back is announced before it is done. So these words
 * count until the last one, also after the end of the generation, and are
 * read before a connection is closed from here: after shutdown() the service
 * cannot say any more, and does no more either.
 *
 * access=wlan: the bearer is the tunnel over WLAN. No key: it is the one of LTE.
 * access=lte-fdd comes with the serving cell: the network it is of, four hex
 * digits of the tracking area and seven of the cell. The service names it in the
 * registration and in calls. Until o2 (Germany) has heard of the cell, each call
 * ends with "unallocated number". Whether the cell is one of TDD is not known
 * here; the network knows its cells.
 *
 * A generation stands for one card and one bearer. A message of another one is
 * dropped. A wrong one closes the connection.
 */

#include <config.h>

#include <string.h>

#include <ModemManager.h>
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-ims-channel.h"
#include "mm-ims-channel-mtk-eccci.h"
#include "mm-log-object.h"

#define CALLS_LEVEL   "1"

struct _MMImsChannelMtkEccci {
    MMImsChannel                      *channel;
    const MMImsChannelMtkEccciEvents  *events;
    gpointer                           user_data;
    gboolean                           has_calls;
};

/*****************************************************************************/

gboolean
mm_ims_channel_mtk_eccci_available (void)
{
    return mm_ims_channel_available ();
}

gboolean
mm_ims_channel_mtk_eccci_is_connected (MMImsChannelMtkEccci *self)
{
    return mm_ims_channel_is_connected (self->channel);
}

/*****************************************************************************/
/* Messages of the service */

static gboolean
parse_answer (const gchar *str,
              gboolean     pending,
              MMImsAnswer *answer)
{
    if (!str)
        return FALSE;
    if (g_str_equal (str, "yes"))
        *answer = MM_IMS_YES;
    else if (g_str_equal (str, "no"))
        *answer = MM_IMS_NO;
    else if (g_str_equal (str, "unknown"))
        *answer = MM_IMS_UNKNOWN;
    else if (pending && g_str_equal (str, "pending"))
        *answer = MM_IMS_PENDING;
    else
        return FALSE;
    return TRUE;
}

static gboolean
parse_status (const MMImsMessage *m,
              MMImsStatus   *status)
{
    static const struct {
        const gchar *name;
        MMImsReason  reason;
    } reasons[] = {
        { "none",                  MM_IMS_REASON_NONE },
        { "unknown",               MM_IMS_REASON_UNKNOWN },
        { "timeout",               MM_IMS_REASON_TIMEOUT },
        { "error",                 MM_IMS_REASON_ERROR },
        { "no-network",            MM_IMS_REASON_NO_NETWORK },
        { "sim-rejected",          MM_IMS_REASON_SIM_REJECTED },
        { "registration-rejected", MM_IMS_REASON_REGISTRATION_REJECTED },
        { "registration-expired",  MM_IMS_REASON_REGISTRATION_EXPIRED },
    };
    const gchar *reason = mm_ims_message_get (m, "reason");
    guint        i;

    memset (status, 0, sizeof (*status));
    if (!parse_answer (mm_ims_message_get (m, "registration"), TRUE, &status->registration) ||
        !parse_answer (mm_ims_message_get (m, "voice"), FALSE, &status->voice) ||
        !reason || !mm_ims_message_get_number (m, "until", &status->registered_until))
        return FALSE;
    for (i = 0; i < G_N_ELEMENTS (reasons); i++) {
        if (g_str_equal (reasons[i].name, reason)) {
            status->reason = reasons[i].reason;
            return TRUE;
        }
    }
    return FALSE;
}

static gboolean
is_call_name (const gchar *str)
{
    gsize len = str ? strspn (str, "0123456789abcdefghijklmnopqrstuvwxyz") : 0;

    return len >= 1 && len <= MM_IMS_CHANNEL_MTK_ECCCI_NAME_LEN && !str[len];
}

static gboolean
is_number (const gchar *str)
{
    gsize len;

    if (*str == '+')
        str++;
    len = strspn (str, "0123456789");
    return len >= 1 && len <= 40 && !str[len];
}

static const gchar *
take_call (MMImsChannelMtkEccci *self,
           const MMImsMessage   *m,
           gboolean              current)
{
    static const gchar *states[] = { "leg", "dialing", "ringing", "incoming", "active", "held", "moved", "ended", NULL };
    const gchar              *leg = mm_ims_message_get (m, "leg");
    const gchar              *retry = mm_ims_message_get (m, "retry");
    MMImsChannelMtkEccciCall  call = {
        .call   = mm_ims_message_get (m, "call"),
        .state  = mm_ims_message_get (m, "state"),
        .number = mm_ims_message_get (m, "number"),
        .reason = mm_ims_message_get (m, "reason"),
    };

    if (!is_call_name (call.call) || !call.state || !g_strv_contains (states, call.state) ||
        (call.number && !is_number (call.number)))
        return "a wrong value in call";
    if (g_str_equal (call.state, "incoming")) {
        if (!leg || (!g_str_equal (leg, "yes") && !g_str_equal (leg, "no")))
            return "a wrong value in call";
        call.leg = g_str_equal (leg, "yes");
        if (!current)
            return NULL;
    } else if (g_str_equal (call.state, "ended")) {
        if (!call.reason || !retry || (!g_str_equal (retry, "cs") && !g_str_equal (retry, "no")))
            return "a wrong value in call";
        call.retry = g_str_equal (retry, "cs");
    }
    self->events->call (&call, self->user_data);
    return NULL;
}

/* NULL: fine, else what is wrong. Nothing here may be used after an event: it can close the channel. */
static const gchar *
take_message (const MMImsMessage *m,
              gboolean            current,
              gpointer            user_data)
{
    MMImsChannelMtkEccci *self = user_data;
    MMImsStatus           status;
    gint64                id = 0;

    /* the values are checked also when the generation is not the present one */
    if (g_str_equal (m->type, "aka")) {
        const gchar *app;
        const gchar *rand;
        const gchar *autn;
        guint64      aka_id;

        if (!mm_ims_message_get_aka (m, &aka_id, &app, &rand, &autn))
            return "a wrong value in aka";
        if (current)
            self->events->aka (aka_id, app, rand, autn, self->user_data);
    } else if (g_str_equal (m->type, "net")) {
        if (!mm_ims_message_get_number (m, "id", &id) || !id)
            return "a wrong value in net";
        if (current)
            self->events->net ((guint64) id, self->user_data);
    } else if (g_str_equal (m->type, "status")) {
        if (!parse_status (m, &status))
            return "a wrong value in status";
        if (current)
            self->events->status (&status, self->user_data);
    } else if (g_str_equal (m->type, "stopped")) {
        if (current)
            self->events->stopped (self->user_data);
    } else if (self->has_calls && g_str_equal (m->type, "calls")) {
        const gchar *ready = mm_ims_message_get (m, "ready");

        if (!ready || (!g_str_equal (ready, "yes") && !g_str_equal (ready, "no")))
            return "a wrong value in calls";
        if (current)
            self->events->calls (g_str_equal (ready, "yes"), self->user_data);
    } else if (self->has_calls && g_str_equal (m->type, "call")) {
        return take_call (self, m, current);
    } else if (self->has_calls && g_str_equal (m->type, "done")) {
        const gchar *ok = mm_ims_message_get (m, "ok");

        if (!mm_ims_message_get_number (m, "id", &id) || !id || !ok || (!g_str_equal (ok, "yes") && !g_str_equal (ok, "no")))
            return "a wrong value in done";
        if (current)
            self->events->done ((guint64) id, g_str_equal (ok, "yes"), self->user_data);
    } else
        return "a message of an unknown type";
    return NULL;
}

static void
last_word (const MMImsMessage *m,
           gpointer            user_data)
{
    if (g_str_equal (m->type, "call"))
        take_call (user_data, m, FALSE);
}

static void
connected (const MMImsMessage *hello,
           gpointer            user_data)
{
    MMImsChannelMtkEccci *self = user_data;

    self->has_calls = (g_strcmp0 (mm_ims_message_get (hello, "calls"), CALLS_LEVEL) == 0);
    if (self->has_calls)
        mm_ims_channel_keep_last_words (self->channel);
    self->events->connected (self->user_data);
}

static void
disconnected (gpointer user_data)
{
    MMImsChannelMtkEccci *self = user_data;

    self->has_calls = FALSE;
    self->events->disconnected (self->user_data);
}

static void
version_differs (gpointer user_data)
{
    MMImsChannelMtkEccci *self = user_data;

    self->events->version_differs (self->user_data);
}

static const MMImsChannelKind kind = {
    .magic           = "imsd-modem",
    .socket          = "sim",
    .service         = "IMS service",
    .hello           = "calls=" CALLS_LEVEL "\n",
    .connected       = connected,
    .disconnected    = disconnected,
    .version_differs = version_differs,
    .message         = take_message,
    .last_word       = last_word,
};

/*****************************************************************************/

gboolean
mm_ims_channel_mtk_eccci_open (MMImsChannelMtkEccci  *self,
                               GError               **error)
{
    return mm_ims_channel_open (self->channel, error);
}

void
mm_ims_channel_mtk_eccci_close (MMImsChannelMtkEccci *self)
{
    mm_ims_channel_close (self->channel);
}

MMImsChannelMtkEccci *
mm_ims_channel_mtk_eccci_new (guint                              slot,
                              gpointer                           log_object,
                              const MMImsChannelMtkEccciEvents  *events,
                              gpointer                           user_data)
{
    MMImsChannelMtkEccci *self = g_new0 (MMImsChannelMtkEccci, 1);

    self->channel = mm_ims_channel_new (&kind, slot, log_object, self);
    self->events = events;
    self->user_data = user_data;
    return self;
}

void
mm_ims_channel_mtk_eccci_free (MMImsChannelMtkEccci *self)
{
    mm_ims_channel_free (self->channel);
    g_free (self);
}

/*****************************************************************************/
/* Generation and messages to the service */

void
mm_ims_channel_mtk_eccci_begin_generation (MMImsChannelMtkEccci *self)
{
    mm_ims_channel_begin_generation (self->channel);
}

void
mm_ims_channel_mtk_eccci_end_generation (MMImsChannelMtkEccci *self)
{
    mm_ims_channel_end_generation (self->channel);
}

static void
append_cell (GString                        *text,
             const MMImsChannelMtkEccciCell *cell)
{
    if (!cell)
        g_string_append (text, "access=wlan\n");
    else if (cell->plmn && cell->tac <= 0xffff && cell->cell <= 0xfffffff)
        g_string_append_printf (text, "access=lte-fdd\nplmn=%s\ntac=%04lx\ncell=%07lx\n", cell->plmn, cell->tac, cell->cell);
}

void
mm_ims_channel_mtk_eccci_send_session (MMImsChannelMtkEccci              *self,
                                       const MMImsChannelMtkEccciSession *session,
                                       gboolean                           service)
{
    GString *text = mm_ims_channel_message (self->channel, "session");

    if (!text)
        return;
    /* the identities of the ISIM are not read, so the USIM has to answer the challenges */
    g_string_append_printf (text, "imsi=%s\nmcc=%s\nmnc=%s\napp=usim\ndev=%s\naddress=%s\npcscf=%s\nservice=%s\n",
                            session->imsi, session->mcc, session->mnc, session->dev, session->address, session->pcscf,
                            service ? "yes" : "no");
    if (session->imei)
        g_string_append_printf (text, "imei=%s\n", session->imei);
    if (session->emergency)
        g_string_append_printf (text, "emergency=%s\n", session->emergency);
    if (session->ebi)
        g_string_append_printf (text, "ebi=%u\n", session->ebi);
    append_cell (text, session->cell);
    mm_ims_channel_send (self->channel, text);
}

void
mm_ims_channel_mtk_eccci_send_net (MMImsChannelMtkEccci           *self,
                                   guint64                         id,
                                   gboolean                        service,
                                   guint                           ebi,
                                   guint                           voice_ebi,
                                   const MMImsChannelMtkEccciCell *cell)
{
    GString *text = mm_ims_channel_message (self->channel, "net");

    if (!text)
        return;
    g_string_append_printf (text, "id=%" G_GUINT64_FORMAT "\nservice=%s\n", id, service ? "yes" : "no");
    if (ebi)
        g_string_append_printf (text, "ebi=%u\n", ebi);
    if (voice_ebi)
        g_string_append_printf (text, "voice-ebi=%u\n", voice_ebi);
    append_cell (text, cell);
    mm_ims_channel_send (self->channel, text);
}

void
mm_ims_channel_mtk_eccci_send_aka (MMImsChannelMtkEccci *self,
                                   guint64               id,
                                   const MMMtkEccciAka  *aka)
{
    static const gchar *results[] = {
        [MM_MTK_ECCCI_AKA_ERROR]   = "error",
        [MM_MTK_ECCCI_AKA_OK]      = "ok",
        [MM_MTK_ECCCI_AKA_SYNC]    = "sync",
        [MM_MTK_ECCCI_AKA_MAC]     = "mac",
        [MM_MTK_ECCCI_AKA_REFUSED] = "refused",
        [MM_MTK_ECCCI_AKA_NO_APP]  = "no-app",
        [MM_MTK_ECCCI_AKA_LOCKED]  = "locked",
        [MM_MTK_ECCCI_AKA_BUSY]    = "busy",
        [MM_MTK_ECCCI_AKA_TIMEOUT] = "timeout",
    };

    mm_ims_channel_send_aka (self->channel, id, results[aka->result], aka->res, aka->ck, aka->ik, aka->auts);
}

void
mm_ims_channel_mtk_eccci_send_stop (MMImsChannelMtkEccci *self,
                                    const gchar          *reason,
                                    gboolean              network,
                                    guint                 limit)
{
    GString *text = mm_ims_channel_message (self->channel, "stop");

    if (!text)
        return;
    g_string_append_printf (text, "reason=%s\nnetwork=%s\nlimit=%u\n", reason, network ? "yes" : "no", limit);
    mm_ims_channel_send (self->channel, text);
}

static void
send_call (MMImsChannelMtkEccci *self,
           const gchar          *type,
           const gchar          *name,
           const gchar          *key,
           const gchar          *value)
{
    GString *text = self->has_calls ? mm_ims_channel_message (self->channel, type) : NULL;

    if (!text)
        return;
    g_string_append_printf (text, "call=%s\n", name);
    if (value)
        g_string_append_printf (text, "%s=%s\n", key, value);
    mm_ims_channel_send (self->channel, text);
}

void
mm_ims_channel_mtk_eccci_dial (MMImsChannelMtkEccci *self,
                               const gchar          *name,
                               const gchar          *number)
{
    send_call (self, "dial", name, "number", number);
}

void
mm_ims_channel_mtk_eccci_accept (MMImsChannelMtkEccci *self,
                                 const gchar          *name)
{
    send_call (self, "accept", name, NULL, NULL);
}

void
mm_ims_channel_mtk_eccci_hangup (MMImsChannelMtkEccci *self,
                                 const gchar          *name,
                                 const gchar          *reason)
{
    send_call (self, "hangup", name, "reason", reason);
}

void
mm_ims_channel_mtk_eccci_switch (MMImsChannelMtkEccci *self,
                                 guint64               id,
                                 const gchar          *from,
                                 const gchar          *to,
                                 gboolean              end)
{
    GString *text = self->has_calls ? mm_ims_channel_message (self->channel, "switch") : NULL;

    if (!text)
        return;
    g_string_append_printf (text, "id=%" G_GUINT64_FORMAT "\n", id);
    if (from)
        g_string_append_printf (text, "from=%s\n", from);
    if (to)
        g_string_append_printf (text, "to=%s\n", to);
    g_string_append_printf (text, "end=%s\n", end ? "yes" : "no");
    mm_ims_channel_send (self->channel, text);
}

void
mm_ims_channel_mtk_eccci_dtmf (MMImsChannelMtkEccci *self,
                               guint64               id,
                               const gchar          *name,
                               const gchar          *digits)
{
    GString *text = self->has_calls ? mm_ims_channel_message (self->channel, "dtmf") : NULL;

    if (!text)
        return;
    g_string_append_printf (text, "id=%" G_GUINT64_FORMAT "\ncall=%s\ndigits=%s\n", id, name, digits);
    mm_ims_channel_send (self->channel, text);
}

void
mm_ims_channel_mtk_eccci_drop (MMImsChannelMtkEccci *self)
{
    mm_ims_channel_drop (self->channel);
}
