/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Authentication on the SIM card of the MediaTek modem of the MT6785.
 *
 *   AT+ESIMAPP=1,0   "+ESIMAPP: 1,<channel>,...": the USIM and the logical
 *                    channel the modem has it open on, 255: none
 *   AT+CGLA=<channel>,<digits>,"<command>"
 *                    "+CGLA: <digits>,"<data><status word>"", here with
 *                    AUTHENTICATE
 *
 * The logical channel belongs to the modem and is never closed here. It can
 * be another one after the card was read again, so it is asked for each time.
 * That also shows whether the AT channel still answers.
 *
 * AT+EAUTH and AT+ESIMAUTH look made for this, but never get an answer, and
 * the AT channel they were sent on refuses nearly everything until the phone
 * is started again. Not to be used, not even as a fallback. As a command that
 * hangs blocks its AT channel, all this has one of its own, never the one
 * ModemManager works with: calls and data go on whatever happens here.
 *
 * The replies have the keys of the connection: the port does not log what goes
 * over it (mm_port_serial_at_set_secret()), and the commands go to the port
 * directly, not through MMBaseModem.
 */

#include <config.h>

#include <string.h>

#include <ModemManager.h>
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-errors-types.h"
#include "mm-ims-card-mtk-eccci.h"
#include "mm-log-object.h"
#include "mm-modem-helpers.h"
#include "mm-port-serial.h"

#define CHECK_COMMAND "+ESIMAPP=1,0"
#define CHECK_TIMEOUT 3 /* seconds */
/* A late reply to AT+CGLA is taken by the port for the one to the check. Then the check is repeated, after a pause in
 * which its own reply arrives and is dropped. */
#define CHECK_TRIES   3
#define CHECK_PAUSE   1 /* seconds */
/* ModemManager gives the whole modem up after 10 commands in a row without a reply on one port */
#define MAX_TIMEOUTS  5
#define NO_CHANNEL    255
#define MAX_CHANNEL   19

struct _MMImsCardMtkEccci {
    GObject         parent;
    MMPortSerialAt *port;
    GList          *checks;    /* tasks */
    guint           tries;
    guint           timeouts;  /* in a row */
    guint           channel;   /* of the USIM, by the last check */
    GTask          *aka;       /* waits for the answer */
    gboolean        sent;      /* AT+CGLA is on the channel, also after its task has ended */
    guint           aka_timer;
    gchar           rand[33];
    gchar           autn[33];
};

G_DEFINE_TYPE (MMImsCardMtkEccci, mm_ims_card_mtk_eccci, G_TYPE_OBJECT)

/*****************************************************************************/
/* Check */

static void check_ready (MMPortSerialAt    *port,
                         GAsyncResult      *res,
                         MMImsCardMtkEccci *self);

/* Takes the reference */
static gboolean
check_send (MMImsCardMtkEccci *self)
{
    mm_port_serial_at_command (self->port, CHECK_COMMAND, CHECK_TIMEOUT, FALSE, FALSE, NULL,
                               (GAsyncReadyCallback) check_ready, self);
    return G_SOURCE_REMOVE;
}

static void
checks_done (MMImsCardMtkEccci *self,
             const GError      *error)
{
    GList *checks = g_steal_pointer (&self->checks);
    GList *l;

    for (l = checks; l; l = g_list_next (l)) {
        if (error)
            g_task_return_error (l->data, g_error_copy (error));
        else
            g_task_return_boolean (l->data, TRUE);
        g_object_unref (l->data);
    }
    g_list_free (checks);
}

static void
count_timeouts (MMImsCardMtkEccci *self,
                const GError      *error)
{
    if (g_error_matches (error, MM_SERIAL_ERROR, MM_SERIAL_ERROR_RESPONSE_TIMEOUT))
        self->timeouts++;
    else
        self->timeouts = 0;
}

static void
check_ready (MMPortSerialAt    *port,
             GAsyncResult      *res,
             MMImsCardMtkEccci *self)
{
    g_autoptr(GError)  error = NULL;
    gchar             *response;
    guint              app = 0;

    self->channel = NO_CHANNEL;
    response = mm_port_serial_at_command_finish (port, res, &error);
    count_timeouts (self, error);
    if (response) {
        gboolean late = !!strstr (response, "+CGLA:");

        if (g_str_has_prefix (response, "+ESIMAPP:")) {
            g_auto(GStrv) fields = g_strsplit (mm_strip_tag (response, "+ESIMAPP:"), ",", 3);

            if (!fields[0] || !fields[1] ||
                !mm_get_uint_from_str (g_strstrip (fields[0]), &app) ||
                !mm_get_uint_from_str (g_strstrip (fields[1]), &self->channel) ||
                app != 1 || self->channel > MAX_CHANNEL)
                self->channel = NO_CHANNEL;
        }
        explicit_bzero (response, strlen (response));
        g_free (response);
        if (late && ++self->tries < CHECK_TRIES) {
            g_timeout_add_seconds (CHECK_PAUSE, (GSourceFunc) check_send, self);
            return;
        }
        if (self->channel == NO_CHANNEL)
            error = g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_NOT_FOUND, "no USIM");
    }
    checks_done (self, error);
    g_object_unref (self);
}

gboolean
mm_ims_card_mtk_eccci_check_finish (MMImsCardMtkEccci  *self,
                                    GAsyncResult       *res,
                                    GError            **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

void
mm_ims_card_mtk_eccci_check (MMImsCardMtkEccci   *self,
                             GAsyncReadyCallback  callback,
                             gpointer             user_data)
{
    gboolean running = !!self->checks;

    self->checks = g_list_append (self->checks, g_task_new (self, NULL, callback, user_data));
    if (running)
        return;
    if (self->timeouts >= MAX_TIMEOUTS) {
        g_autoptr(GError) error = NULL;

        error = g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "the AT channel is dead, not used again");
        checks_done (self, error);
        return;
    }
    self->tries = 0;
    check_send (g_object_ref (self));
}

/*****************************************************************************/
/* Authentication */

static void
aka_free (MMMtkEccciAka *aka)
{
    explicit_bzero (aka, sizeof (*aka));
    g_free (aka);
}

void
mm_ims_card_mtk_eccci_authenticate_finish (MMImsCardMtkEccci *self,
                                           GAsyncResult      *res,
                                           MMMtkEccciAka     *aka)
{
    MMMtkEccciAka *result = g_task_propagate_pointer (G_TASK (res), NULL);

    *aka = *result;
    aka_free (result);
}

static void
return_aka (GTask               *task,
            const MMMtkEccciAka *aka)
{
    MMMtkEccciAka *copy = g_new (MMMtkEccciAka, 1);

    *copy = *aka;
    g_task_return_pointer (task, copy, (GDestroyNotify) aka_free);
    g_object_unref (task);
}

static void
return_result (GTask               *task,
               MMMtkEccciAkaResult  result)
{
    MMMtkEccciAka aka = { .result = result };

    return_aka (task, &aka);
}

static void
aka_done (MMImsCardMtkEccci   *self,
          const MMMtkEccciAka *aka)
{
    if (self->aka_timer) {
        g_source_remove (self->aka_timer);
        self->aka_timer = 0;
    }
    if (self->aka)
        return_aka (g_steal_pointer (&self->aka), aka);
}

/* Together for the check and the card */
static gboolean
aka_timeout_cb (MMImsCardMtkEccci *self)
{
    MMMtkEccciAka aka = { .result = MM_MTK_ECCCI_AKA_TIMEOUT };

    self->aka_timer = 0;
    aka_done (self, &aka);
    return G_SOURCE_REMOVE;
}

static MMMtkEccciAkaResult
result_from_error (const GError *error)
{
    if (g_error_matches (error, MM_SERIAL_ERROR, MM_SERIAL_ERROR_RESPONSE_TIMEOUT))
        return MM_MTK_ECCCI_AKA_TIMEOUT;
    if (g_error_matches (error, MM_CORE_ERROR, MM_CORE_ERROR_NOT_FOUND))
        return MM_MTK_ECCCI_AKA_NO_APP;
    if (error->domain != MM_MOBILE_EQUIPMENT_ERROR)
        return MM_MTK_ECCCI_AKA_ERROR;
    switch (error->code) {
    case MM_MOBILE_EQUIPMENT_ERROR_SIM_BUSY:
        return MM_MTK_ECCCI_AKA_BUSY;
    case MM_MOBILE_EQUIPMENT_ERROR_SIM_PIN:
    case MM_MOBILE_EQUIPMENT_ERROR_SIM_PUK:
    case MM_MOBILE_EQUIPMENT_ERROR_SIM_PIN2:
    case MM_MOBILE_EQUIPMENT_ERROR_SIM_PUK2:
        return MM_MTK_ECCCI_AKA_LOCKED;
    default:
        return MM_MTK_ECCCI_AKA_ERROR;
    }
}

static void cgla_ready (MMPortSerialAt    *port,
                        GAsyncResult      *res,
                        MMImsCardMtkEccci *self);

/* apdu: hex digits after the class byte */
static void
cgla_send (MMImsCardMtkEccci *self,
           const gchar       *apdu)
{
    gchar cmd[120];
    guint channel = self->channel;

    self->sent = TRUE;
    g_snprintf (cmd, sizeof (cmd), "+CGLA=%u,%u,\"%02X%s\"", channel, (guint) strlen (apdu) + 2,
                channel < 4 ? channel : channel + 0x3c, apdu);
    mm_port_serial_at_command (self->port, cmd, MM_IMS_CARD_MTK_ECCCI_TIMEOUT, FALSE, FALSE, NULL,
                               (GAsyncReadyCallback) cgla_ready, g_object_ref (self));
    explicit_bzero (cmd, sizeof (cmd));
}

static void
cgla_ready (MMPortSerialAt    *port,
            GAsyncResult      *res,
            MMImsCardMtkEccci *self)
{
    g_autoptr(GError)  error = NULL;
    MMMtkEccciAka      aka = { 0 };
    gchar             *response;
    guint              more = 0;

    self->sent = FALSE;
    response = mm_port_serial_at_command_finish (port, res, &error);
    count_timeouts (self, error);
    if (response) {
        mm_mtk_eccci_parse_cgla_response (response, &aka, &more);
        explicit_bzero (response, strlen (response));
        g_free (response);
    } else
        aka.result = result_from_error (error);
    if (more && self->aka && self->rand[0]) {
        gchar apdu[16];

        /* GET RESPONSE, once */
        self->rand[0] = '\0';
        g_snprintf (apdu, sizeof (apdu), "C00000%02X", more);
        cgla_send (self, apdu);
    } else
        aka_done (self, &aka);
    explicit_bzero (&aka, sizeof (aka));
    g_object_unref (self);
}

static void
aka_check_ready (MMImsCardMtkEccci *self,
                 GAsyncResult      *res,
                 GTask             *task)
{
    g_autoptr(GError) error = NULL;

    if (!mm_ims_card_mtk_eccci_check_finish (self, res, &error)) {
        if (self->aka == task) {
            MMMtkEccciAka aka = { .result = result_from_error (error) };

            aka_done (self, &aka);
        }
    } else if (self->aka == task) {
        gchar apdu[96];

        /* AUTHENTICATE, 3GPP context, the answer as long as it is */
        g_snprintf (apdu, sizeof (apdu), "8800812210%s10%s00", self->rand, self->autn);
        cgla_send (self, apdu);
        explicit_bzero (apdu, sizeof (apdu));
    }
    g_object_unref (task);
}

void
mm_ims_card_mtk_eccci_authenticate (MMImsCardMtkEccci   *self,
                                    const gchar         *rand,
                                    const gchar         *autn,
                                    GAsyncReadyCallback  callback,
                                    gpointer             user_data)
{
    GTask *task = g_task_new (self, NULL, callback, user_data);

    if (self->aka || self->sent) {
        return_result (task, MM_MTK_ECCCI_AKA_BUSY);
        return;
    }
    if (!mm_mtk_eccci_is_hex (rand, 32) || !mm_mtk_eccci_is_hex (autn, 32)) {
        return_result (task, MM_MTK_ECCCI_AKA_ERROR);
        return;
    }
    self->aka = task;
    self->aka_timer = g_timeout_add_seconds (MM_IMS_CARD_MTK_ECCCI_TIMEOUT, (GSourceFunc) aka_timeout_cb, self);
    memcpy (self->rand, rand, sizeof (self->rand));
    memcpy (self->autn, autn, sizeof (self->autn));
    mm_ims_card_mtk_eccci_check (self, (GAsyncReadyCallback) aka_check_ready, g_object_ref (task));
}

/*****************************************************************************/

MMImsCardMtkEccci *
mm_ims_card_mtk_eccci_new (MMPortSerialAt  *port,
                           GError         **error)
{
    MMImsCardMtkEccci *self;

    mm_port_serial_at_set_secret (port);
    /* the commands every other AT port gets when it is opened: not on this one */
    g_object_set (port, MM_PORT_SERIAL_AT_INIT_SEQUENCE_ENABLED, FALSE, NULL);
    if (!mm_port_serial_open (MM_PORT_SERIAL (port), error))
        return NULL;
    self = g_object_new (MM_TYPE_IMS_CARD_MTK_ECCCI, NULL);
    self->port = g_object_ref (port);
    return self;
}

static void
mm_ims_card_mtk_eccci_init (MMImsCardMtkEccci *self)
{
    self->channel = NO_CHANNEL;
}

static void
finalize (GObject *object)
{
    MMImsCardMtkEccci *self = MM_IMS_CARD_MTK_ECCCI (object);

    /* a running command or task has a reference */
    g_assert (!self->aka && !self->checks);
    if (self->port) {
        mm_port_serial_close (MM_PORT_SERIAL (self->port));
        g_object_unref (self->port);
    }
    G_OBJECT_CLASS (mm_ims_card_mtk_eccci_parent_class)->finalize (object);
}

static void
mm_ims_card_mtk_eccci_class_init (MMImsCardMtkEccciClass *klass)
{
    G_OBJECT_CLASS (klass)->finalize = finalize;
}
