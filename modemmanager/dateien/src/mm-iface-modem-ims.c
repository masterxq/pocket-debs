/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <errno.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/timerfd.h>
#include <glib-unix.h>

#include <ModemManager.h>
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-iface-modem.h"
#include "mm-iface-modem-ims.h"
#include "mm-iface-modem-voice.h"
#include "mm-gdbus-modem-ims.h"
#include "mm-base-modem.h"
#include "mm-base-sim.h"
#include "mm-call-list.h"
#include "mm-context.h"
#include "mm-error-helpers.h"
#include "mm-log-object.h"

#define IMS_CONTEXT_TAG "ims-context-tag"

static GQuark ims_context_quark;

G_DEFINE_INTERFACE (MMIfaceModemIms, mm_iface_modem_ims, MM_TYPE_IFACE_MODEM)

/*****************************************************************************/

typedef struct {
    /* what the phone model offers and, once that has been checked, the modem software does */
    gboolean     settings_loaded;
    gboolean     offered[MM_IMS_ACCESS_N];

    /* the SIM card; its identifier must not get into the log */
    gchar       *iccid;
    gboolean     desired_known;
    gboolean     desired[MM_IMS_ACCESS_N];

    /* the wish on its way into the modem */
    gboolean     calls_known; /* enabled, and the calls of the modem have been read */
    gboolean     applying;
    gboolean     apply_again;
    gboolean     waiting;       /* for the end of a call or for the plugin */
    gboolean     sent[MM_IMS_ACCESS_N];
    gboolean     applied_known;
    gboolean     apply_failed;
    gboolean     applied[MM_IMS_ACCESS_N];
    GTask       *enabling_task; /* waits for the first set_desired() */
    gboolean     call_list_connected;
    guint        calls_changed_id;
    gboolean     foreign_calls; /* set up before ModemManager was started, without a call object */

    /* what the modem reports */
    gboolean     enabled;
    gboolean     leaving; /* ModemManager ends */
    guint        n_reports[MM_IMS_ACCESS_N];
    MMImsStatus  status[MM_IMS_ACCESS_N];
    gint         expiry_fd[MM_IMS_ACCESS_N];
    guint        expiry_id[MM_IMS_ACCESS_N];
} ImsContext;

static void
expiry_stop (ImsContext  *ctx,
             MMImsAccess  access)
{
    if (ctx->expiry_id[access]) {
        g_source_remove (ctx->expiry_id[access]);
        ctx->expiry_id[access] = 0;
    }
    if (ctx->expiry_fd[access] >= 0) {
        close (ctx->expiry_fd[access]);
        ctx->expiry_fd[access] = -1;
    }
}

static void
ims_context_free (ImsContext *ctx)
{
    guint a;

    g_assert (!ctx->enabling_task);
    for (a = 0; a < MM_IMS_ACCESS_N; a++)
        expiry_stop (ctx, a);
    if (ctx->calls_changed_id)
        g_source_remove (ctx->calls_changed_id);
    g_free (ctx->iccid);
    g_slice_free (ImsContext, ctx);
}

static ImsContext *
get_ims_context (MMIfaceModemIms *self)
{
    ImsContext *ctx;
    guint       a;

    if (G_UNLIKELY (!ims_context_quark))
        ims_context_quark = g_quark_from_static_string (IMS_CONTEXT_TAG);

    ctx = g_object_get_qdata (G_OBJECT (self), ims_context_quark);
    if (!ctx) {
        ctx = g_slice_new0 (ImsContext);
        for (a = 0; a < MM_IMS_ACCESS_N; a++)
            ctx->expiry_fd[a] = -1;
        g_object_set_qdata_full (G_OBJECT (self), ims_context_quark, ctx, (GDestroyNotify)ims_context_free);
    }
    return ctx;
}

/*****************************************************************************/
/* D-Bus properties */

static const gchar *access_names[MM_IMS_ACCESS_N] = { "voice over LTE", "Wi-Fi calling" };

static const gchar *
answer_string (MMImsAnswer answer)
{
    switch (answer) {
    case MM_IMS_NO:
        return "no";
    case MM_IMS_YES:
        return "yes";
    case MM_IMS_PENDING:
        return "pending";
    case MM_IMS_UNKNOWN:
    default:
        return "unknown";
    }
}

static const gchar *
reason_string (MMImsReason reason)
{
    switch (reason) {
    case MM_IMS_REASON_NONE:
        return "none";
    case MM_IMS_REASON_TIMEOUT:
        return "timeout";
    case MM_IMS_REASON_ERROR:
        return "error";
    case MM_IMS_REASON_NOT_SUPPORTED:
        return "not-supported";
    case MM_IMS_REASON_NOT_PROVISIONED:
        return "not-provisioned";
    case MM_IMS_REASON_VERSION_MISMATCH:
        return "version-mismatch";
    case MM_IMS_REASON_NO_NETWORK:
        return "no-network";
    case MM_IMS_REASON_DATA_REJECTED:
        return "data-rejected";
    case MM_IMS_REASON_EPDG_UNREACHABLE:
        return "epdg-unreachable";
    case MM_IMS_REASON_SIM_REJECTED:
        return "sim-rejected";
    case MM_IMS_REASON_REGISTRATION_REJECTED:
        return "registration-rejected";
    case MM_IMS_REASON_REGISTRATION_EXPIRED:
        return "registration-expired";
    case MM_IMS_REASON_TUNNEL_LOST:
        return "tunnel-lost";
    case MM_IMS_REASON_UNKNOWN:
    default:
        return "unknown";
    }
}

static const gchar *
call_access_string (MMImsCallAccess access)
{
    switch (access) {
    case MM_IMS_CALL_NONE:
        return "none";
    case MM_IMS_CALL_CS:
        return "cs";
    case MM_IMS_CALL_LTE:
        return "lte";
    case MM_IMS_CALL_WLAN:
        return "wlan";
    case MM_IMS_CALL_UNKNOWN:
    default:
        return "unknown";
    }
}

static gboolean has_known_calls (MMIfaceModemIms *self);

static MMImsCallAccess
call_access (MMIfaceModemIms *self)
{
    if (!has_known_calls (self))
        return get_ims_context (self)->foreign_calls ? MM_IMS_CALL_UNKNOWN : MM_IMS_CALL_NONE;
    if (!MM_IFACE_MODEM_IMS_GET_IFACE (self)->call_access)
        return MM_IMS_CALL_UNKNOWN;
    return MM_IFACE_MODEM_IMS_GET_IFACE (self)->call_access (self);
}

gboolean
mm_iface_modem_ims_has_wlan_voice (MMIfaceModemIms *self)
{
    const MMImsStatus *wlan = &get_ims_context (self)->status[MM_IMS_ACCESS_WLAN];

    return wlan->registration == MM_IMS_YES && wlan->voice == MM_IMS_YES;
}

/* Without a registration in the mobile network only emergency calls are allowed, except over WLAN */
static void
publish_emergency_only (MMIfaceModemIms *self)
{
    g_autoptr(MmGdbusModemVoiceSkeleton) skeleton = NULL;
    MMModemState                         state = MM_MODEM_STATE_UNKNOWN;

    g_object_get (self,
                  MM_IFACE_MODEM_VOICE_DBUS_SKELETON, &skeleton,
                  MM_IFACE_MODEM_STATE,               &state,
                  NULL);
    if (skeleton)
        mm_gdbus_modem_voice_set_emergency_only (MM_GDBUS_MODEM_VOICE (skeleton),
                                                 state < MM_MODEM_STATE_REGISTERED &&
                                                 !mm_iface_modem_ims_has_wlan_voice (self));
}

static void
publish (MMIfaceModemIms *self)
{
    g_autoptr(MmTuxlingModemImsSkeleton)  skeleton = NULL;
    ImsContext                           *ctx;
    const gchar                          *desired[MM_IMS_ACCESS_N];
    const MMImsStatus                    *lte;
    const MMImsStatus                    *wlan;
    gboolean                              pending = FALSE;
    guint                                 a;

    g_object_get (self, MM_IFACE_MODEM_IMS_DBUS_SKELETON, &skeleton, NULL);
    if (!skeleton)
        return;

    ctx = get_ims_context (self);
    for (a = 0; a < MM_IMS_ACCESS_N; a++) {
        desired[a] = answer_string (!ctx->offered[a] ? MM_IMS_NO :
                                    !ctx->desired_known ? MM_IMS_UNKNOWN :
                                    ctx->desired[a] ? MM_IMS_YES : MM_IMS_NO);
        if (ctx->waiting &&
            (!ctx->applied_known || ctx->applied[a] != mm_iface_modem_ims_get_desired (self, a)))
            pending = TRUE;
    }
    lte = &ctx->status[MM_IMS_ACCESS_LTE];
    wlan = &ctx->status[MM_IMS_ACCESS_WLAN];

    g_object_set (skeleton,
                  "volte-offered",       ctx->offered[MM_IMS_ACCESS_LTE],
                  "volte-supported",     answer_string (lte->supported),
                  "volte-desired",       desired[MM_IMS_ACCESS_LTE],
                  "volte-registration",  answer_string (lte->registration),
                  "volte-voice",         answer_string (lte->voice),
                  "volte-reason",        reason_string (lte->reason),
                  "vowifi-offered",      ctx->offered[MM_IMS_ACCESS_WLAN],
                  "vowifi-supported",    answer_string (wlan->supported),
                  "vowifi-desired",      desired[MM_IMS_ACCESS_WLAN],
                  "vowifi-registration", answer_string (wlan->registration),
                  "vowifi-voice",        answer_string (wlan->voice),
                  "vowifi-reason",       reason_string (wlan->reason),
                  "call-access",         call_access_string (call_access (self)),
                  "change-pending",      pending,
                  NULL);
    publish_emergency_only (self);
}

/*****************************************************************************/
/* Status of the modem */

static gint64
boottime_ms (void)
{
    struct timespec now;

    clock_gettime (CLOCK_BOOTTIME, &now);
    return (gint64) now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void
status_expired (MMImsStatus *status)
{
    status->registration = MM_IMS_UNKNOWN;
    status->voice = MM_IMS_UNKNOWN;
    status->reason = MM_IMS_REASON_REGISTRATION_EXPIRED;
    status->registered_until = 0;
}

static gboolean
expiry_cb (gint             fd,
           GIOCondition     condition,
           MMIfaceModemIms *self)
{
    ImsContext *ctx;
    guint       a;

    ctx = get_ims_context (self);
    for (a = 0; a < MM_IMS_ACCESS_N && ctx->expiry_fd[a] != fd; a++);
    g_assert (a < MM_IMS_ACCESS_N);

    mm_obj_info (self, "%s: the registration has expired", access_names[a]);
    ctx->expiry_id[a] = 0;
    expiry_stop (ctx, a);
    status_expired (&ctx->status[a]);
    publish (self);
    return G_SOURCE_REMOVE;
}

/* The clock goes on while the phone sleeps, but the timer does not wake it: it runs out at the next resume. */
static void
expiry_start (MMIfaceModemIms *self,
              MMImsAccess      access,
              gint64           until)
{
    ImsContext        *ctx = get_ims_context (self);
    struct itimerspec  at = { .it_value = { .tv_sec = until / 1000, .tv_nsec = (until % 1000) * 1000000 } };
    gint               fd;

    fd = timerfd_create (CLOCK_BOOTTIME, TFD_CLOEXEC | TFD_NONBLOCK);
    if (fd < 0 || timerfd_settime (fd, TFD_TIMER_ABSTIME, &at, NULL) < 0) {
        mm_obj_warn (self, "no timer for the end of the registration: %s", g_strerror (errno));
        if (fd >= 0)
            close (fd);
        return;
    }
    ctx->expiry_fd[access] = fd;
    ctx->expiry_id[access] = g_unix_fd_add (fd, G_IO_IN, (GUnixFDSourceFunc)expiry_cb, self);
}

static void
set_status (MMIfaceModemIms   *self,
            MMImsAccess        access,
            const MMImsStatus *status)
{
    ImsContext  *ctx = get_ims_context (self);
    MMImsStatus *now = &ctx->status[access];
    MMImsStatus  before = *now;

    expiry_stop (ctx, access);
    *now = *status;

    if (now->registration == MM_IMS_YES && now->registered_until > 0 && now->registered_until <= boottime_ms ())
        status_expired (now);

    /* no telephony without a registration */
    if (now->registration == MM_IMS_YES) {
        if (now->voice == MM_IMS_YES && now->supported != MM_IMS_NO)
            now->reason = MM_IMS_REASON_NONE;
        if (now->registered_until > 0)
            expiry_start (self, access, now->registered_until);
    } else
        now->voice = (now->registration == MM_IMS_UNKNOWN) ? MM_IMS_UNKNOWN : MM_IMS_NO;

    /* a refusal always has a reason, even an unknown one */
    if (now->supported == MM_IMS_NO && now->reason == MM_IMS_REASON_NONE)
        now->reason = MM_IMS_REASON_UNKNOWN;

    /* the modem knows nothing of settings it did not take */
    if (ctx->apply_failed && now->registration != MM_IMS_YES &&
        (now->reason == MM_IMS_REASON_NONE || now->reason == MM_IMS_REASON_UNKNOWN))
        now->reason = MM_IMS_REASON_ERROR;

    if (before.supported != now->supported || before.registration != now->registration ||
        before.voice != now->voice || before.reason != now->reason)
        mm_obj_info (self, "%s: supported %s, registered %s, voice %s, reason %s", access_names[access],
                     answer_string (now->supported), answer_string (now->registration),
                     answer_string (now->voice), reason_string (now->reason));
}

static gboolean
works_without_radio (MMIfaceModemIms *self)
{
    return MM_IFACE_MODEM_IMS_GET_IFACE (self)->wlan_without_radio && !get_ims_context (self)->leaving;
}

gboolean
mm_iface_modem_ims_stays_on (MMIfaceModemIms *self)
{
    return works_without_radio (self) && mm_iface_modem_ims_get_desired (self, MM_IMS_ACCESS_WLAN);
}

void
mm_iface_modem_ims_leave (MMIfaceModemIms *self)
{
    get_ims_context (self)->leaving = TRUE;
}

void
mm_iface_modem_ims_call_access_changed (MMIfaceModemIms *self)
{
    publish (self);
}

void
mm_iface_modem_ims_update_status (MMIfaceModemIms   *self,
                                  MMImsAccess        access,
                                  const MMImsStatus *status)
{
    ImsContext *ctx = get_ims_context (self);

    if (!ctx->offered[access] || !(ctx->enabled || (access == MM_IMS_ACCESS_WLAN && works_without_radio (self))))
        return;
    ctx->n_reports[access]++;
    set_status (self, access, status);
    publish (self);
}

/* The registration is no longer known; whether the SIM is allowed to stays */
static void
forget_registration (MMIfaceModemIms *self,
                     MMImsReason      reason)
{
    ImsContext  *ctx = get_ims_context (self);
    MMImsStatus  status = { 0 };
    guint        a;

    for (a = 0; a < MM_IMS_ACCESS_N; a++) {
        if (!ctx->offered[a] || (!ctx->enabled && a == MM_IMS_ACCESS_WLAN && mm_iface_modem_ims_stays_on (self)))
            continue;
        status.supported = ctx->status[a].supported;
        status.reason = (status.supported == MM_IMS_NO) ? ctx->status[a].reason : reason;
        set_status (self, a, &status);
    }
    publish (self);
}

typedef struct {
    guint n_reports[MM_IMS_ACCESS_N];
} LoadStatusContext;

static gboolean
load_status_finish (MMIfaceModemIms  *self,
                    GAsyncResult     *res,
                    GError          **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
load_status_ready (MMIfaceModemIms *self,
                   GAsyncResult    *res,
                   GTask           *task)
{
    ImsContext        *ctx = get_ims_context (self);
    LoadStatusContext *load = g_task_get_task_data (task);
    MMImsStatus        status[MM_IMS_ACCESS_N];
    GError            *error = NULL;
    guint              a;

    memset (status, 0, sizeof (status));
    if (!MM_IFACE_MODEM_IMS_GET_IFACE (self)->load_status_finish (self, res, status, &error)) {
        for (a = 0; a < MM_IMS_ACCESS_N; a++) {
            status[a] = (MMImsStatus) { .supported = ctx->status[a].supported, .reason = MM_IMS_REASON_ERROR };
            if (status[a].supported == MM_IMS_NO)
                status[a].reason = ctx->status[a].reason;
        }
    }

    for (a = 0; a < MM_IMS_ACCESS_N; a++) {
        /* a report since the question is newer than the answer */
        if (ctx->enabled && ctx->offered[a] && load->n_reports[a] == ctx->n_reports[a])
            set_status (self, a, &status[a]);
    }
    publish (self);

    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
load_status (MMIfaceModemIms     *self,
             GAsyncReadyCallback  callback,
             gpointer             user_data)
{
    ImsContext        *ctx = get_ims_context (self);
    LoadStatusContext *load;
    GTask             *task;

    task = g_task_new (self, NULL, callback, user_data);
    if (!ctx->enabled ||
        !MM_IFACE_MODEM_IMS_GET_IFACE (self)->load_status ||
        !MM_IFACE_MODEM_IMS_GET_IFACE (self)->load_status_finish) {
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }

    load = g_new0 (LoadStatusContext, 1);
    memcpy (load->n_reports, ctx->n_reports, sizeof (load->n_reports));
    g_task_set_task_data (task, load, g_free);
    MM_IFACE_MODEM_IMS_GET_IFACE (self)->load_status (self, (GAsyncReadyCallback)load_status_ready, task);
}

/*****************************************************************************/
/* The wish for the SIM */

/* Phone model, and the wish stored for the card of this modem object. Another card makes another modem object. */
static void
load_settings (MMIfaceModemIms *self)
{
    ImsContext           *ctx = get_ims_context (self);
    g_autoptr(MMBaseSim)  sim = NULL;
    g_autoptr(GError)     error = NULL;

    g_clear_pointer (&ctx->iccid, g_free);
    ctx->desired_known = FALSE;
    memset (ctx->offered, 0, sizeof (ctx->offered));

    if (!MM_IFACE_MODEM_IMS_GET_IFACE (self)->check_support ||
        !MM_IFACE_MODEM_IMS_GET_IFACE (self)->check_support_finish ||
        !MM_IFACE_MODEM_IMS_GET_IFACE (self)->set_desired ||
        !MM_IFACE_MODEM_IMS_GET_IFACE (self)->set_desired_finish)
        return;
    mm_ims_settings_load_model (mm_context_get_test_ims_root (), ctx->offered, self);

    g_object_get (self, MM_IFACE_MODEM_SIM, &sim, NULL);
    if (sim)
        ctx->iccid = mm_gdbus_sim_dup_sim_identifier (MM_GDBUS_SIM (sim));
    if (!ctx->iccid || !ctx->iccid[0]) {
        g_clear_pointer (&ctx->iccid, g_free);
        return;
    }
    ctx->desired_known = mm_ims_settings_load_desired (mm_context_get_test_ims_root (), ctx->iccid, ctx->desired,
                                                       self, &error);
    if (!ctx->desired_known)
        mm_obj_warn (self, "voice over IMS stays off: %s", error->message);
    ctx->settings_loaded = TRUE;
}

gboolean
mm_iface_modem_ims_get_desired (MMIfaceModemIms *self,
                                MMImsAccess      access)
{
    ImsContext *ctx = get_ims_context (self);

    /* asked before the interface is initialized */
    if (!ctx->settings_loaded)
        load_settings (self);
    return ctx->offered[access] && ctx->desired_known && ctx->desired[access];
}

static void
count_calls (MMBaseCall *call,
             guint      *n_calls)
{
    switch (mm_base_call_get_state (call)) {
    case MM_CALL_STATE_UNKNOWN: /* not started yet */
    case MM_CALL_STATE_TERMINATED:
        break;
    case MM_CALL_STATE_DIALING:
    case MM_CALL_STATE_RINGING_OUT:
    case MM_CALL_STATE_RINGING_IN:
    case MM_CALL_STATE_ACTIVE:
    case MM_CALL_STATE_HELD:
    case MM_CALL_STATE_WAITING:
    default:
        (*n_calls)++;
        break;
    }
}

static gboolean
has_known_calls (MMIfaceModemIms *self)
{
    g_autoptr(MMCallList) list = NULL;
    guint                 n_calls = 0;

    g_object_get (self, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
    if (list)
        mm_call_list_foreach (list, (MMCallListForeachFunc)count_calls, &n_calls);
    return n_calls > 0;
}

static gboolean
has_calls (MMIfaceModemIms *self)
{
    return get_ims_context (self)->foreign_calls || has_known_calls (self);
}

static void apply_desired (MMIfaceModemIms *self);

static void interface_enabling_step (GTask *task);

static void
enabling_goes_on (ImsContext *ctx)
{
    GTask *task;

    if ((task = g_steal_pointer (&ctx->enabling_task)))
        interface_enabling_step (task);
}

static void
set_desired_ready (MMIfaceModemIms *self,
                   GAsyncResult    *res)
{
    ImsContext        *ctx = get_ims_context (self);
    g_autoptr(GError)  error = NULL;

    ctx->applying = FALSE;
    ctx->apply_failed = FALSE;
    MM_IFACE_MODEM_IMS_GET_IFACE (self)->set_desired_finish (self, res, &error);
    if (g_error_matches (error, MM_CORE_ERROR, MM_CORE_ERROR_RETRY)) {
        /* what the modem has is still what it had before */
        mm_obj_info (self, "settings for voice over IMS have to wait: %s", error->message);
        ctx->waiting = ctx->calls_known;
    } else if (ctx->calls_known) {
        /* an error is not tried again before the next change or the next time the modem is enabled */
        ctx->waiting = FALSE;
        memcpy (ctx->applied, ctx->sent, sizeof (ctx->applied));
        ctx->applied_known = TRUE;
        if (error) {
            mm_obj_warn (self, "the modem did not take the settings for voice over IMS: %s", error->message);
            ctx->apply_failed = TRUE;
            forget_registration (self, MM_IMS_REASON_ERROR);
        }
    }

    if (ctx->apply_again) {
        ctx->apply_again = FALSE;
        apply_desired (self);
    }
    publish (self);
    if (!ctx->applying)
        enabling_goes_on (ctx);

    /* reference of apply_desired() */
    g_object_unref (self);
}

static void
apply_desired (MMIfaceModemIms *self)
{
    ImsContext *ctx = get_ims_context (self);
    guint       a;

    if (!ctx->calls_known)
        return;

    /* without the radio only for Wi-Fi calling, the rest waits until the modem is enabled */
    if (!ctx->enabled && !ctx->applied[MM_IMS_ACCESS_WLAN] && !mm_iface_modem_ims_get_desired (self, MM_IMS_ACCESS_WLAN))
        return;

    if (ctx->applying) {
        ctx->apply_again = TRUE;
        return;
    }

    for (a = 0; a < MM_IMS_ACCESS_N && ctx->applied[a] == mm_iface_modem_ims_get_desired (self, a); a++);
    if (ctx->applied_known && a == MM_IMS_ACCESS_N) {
        ctx->waiting = FALSE;
        return;
    }

    if (has_calls (self)) {
        if (!ctx->waiting)
            mm_obj_info (self, "settings for voice over IMS wait for the end of the call");
        ctx->waiting = TRUE;
        return;
    }

    for (a = 0; a < MM_IMS_ACCESS_N; a++)
        ctx->sent[a] = mm_iface_modem_ims_get_desired (self, a);
    ctx->applying = TRUE;
    g_object_ref (self);
    mm_obj_info (self, "setting voice over LTE %s, Wi-Fi calling %s",
                 ctx->sent[MM_IMS_ACCESS_LTE] ? "on" : "off", ctx->sent[MM_IMS_ACCESS_WLAN] ? "on" : "off");
    MM_IFACE_MODEM_IMS_GET_IFACE (self)->set_desired (self,
                                                      ctx->sent[MM_IMS_ACCESS_LTE],
                                                      ctx->sent[MM_IMS_ACCESS_WLAN],
                                                      (GAsyncReadyCallback)set_desired_ready,
                                                      NULL);
}

void
mm_iface_modem_ims_retry_desired (MMIfaceModemIms *self)
{
    ImsContext *ctx = get_ims_context (self);

    if (!ctx->waiting && !ctx->applying)
        return;
    apply_desired (self);
    publish (self);
}

static gboolean
calls_changed_cb (MMIfaceModemIms *self)
{
    get_ims_context (self)->calls_changed_id = 0;
    if (!has_calls (self))
        apply_desired (self);
    publish (self);
    return G_SOURCE_REMOVE;
}

/* In an idle: with two calls several changes come at once */
static void
calls_changed (MMIfaceModemIms *self)
{
    ImsContext *ctx = get_ims_context (self);

    if (!ctx->calls_changed_id)
        ctx->calls_changed_id = g_idle_add ((GSourceFunc)calls_changed_cb, self);
}

/* The modem has told all its calls. After a restart of ModemManager during a call most plugins make no object for it. */
void
mm_iface_modem_ims_calls_reported (MMIfaceModemIms *self,
                                   gboolean         has_any)
{
    ImsContext *ctx = get_ims_context (self);
    gboolean    foreign_calls = has_any && !has_known_calls (self);

    if (!ctx->enabled || foreign_calls == ctx->foreign_calls)
        return;
    ctx->foreign_calls = foreign_calls;
    calls_changed (self);
}

static void
call_connect (MMBaseCall      *call,
              MMIfaceModemIms *self)
{
    g_signal_connect_object (call, "state-changed", G_CALLBACK (calls_changed), self, G_CONNECT_SWAPPED);
}

static void
call_added (MMCallList      *list,
            const gchar     *path,
            MMIfaceModemIms *self)
{
    call_connect (mm_call_list_get_call (list, path), self);
}

static void
connect_call_list (MMIfaceModemIms *self)
{
    ImsContext            *ctx = get_ims_context (self);
    g_autoptr(MMCallList)  list = NULL;

    /* one list for the whole life of the modem object */
    g_object_get (self, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
    if (!list || ctx->call_list_connected)
        return;
    ctx->call_list_connected = TRUE;
    mm_call_list_foreach (list, (MMCallListForeachFunc)call_connect, self);
    g_signal_connect_object (list, MM_CALL_ADDED, G_CALLBACK (call_added), self, 0);
    g_signal_connect_object (list, MM_CALL_DELETED, G_CALLBACK (calls_changed), self, G_CONNECT_SWAPPED);
}

/*****************************************************************************/
/* Handle SetVolteDesired() and SetVowifiDesired() */

typedef struct {
    GDBusMethodInvocation *invocation;
    MMImsAccess            access;
    gboolean               desired;
} HandleSetDesiredContext;

static void
handle_set_desired_context_free (HandleSetDesiredContext *hctx)
{
    g_object_unref (hctx->invocation);
    g_slice_free (HandleSetDesiredContext, hctx);
}

static gboolean
handle_set_desired_run (MMIfaceModemIms          *self,
                        HandleSetDesiredContext  *hctx,
                        GError                  **error)
{
    ImsContext        *ctx = get_ims_context (self);
    g_autoptr(GError)  inner_error = NULL;

    if (!ctx->offered[hctx->access]) {
        g_set_error (error, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED, "this phone does not offer %s",
                     access_names[hctx->access]);
        return FALSE;
    }
    if (!ctx->iccid) {
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                             "no SIM card with a readable identifier");
        return FALSE;
    }
    if (!mm_ims_settings_store_desired (mm_context_get_test_ims_root (), ctx->iccid, hctx->access, hctx->desired,
                                        self, &inner_error) ||
        !mm_ims_settings_load_desired (mm_context_get_test_ims_root (), ctx->iccid, ctx->desired,
                                       self, &inner_error)) {
        g_set_error (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "the wish cannot be stored: %s",
                     inner_error->message);
        return FALSE;
    }
    ctx->desired_known = TRUE;
    mm_obj_info (self, "%s is %s for this SIM card", access_names[hctx->access],
                 hctx->desired ? "wanted" : "not wanted");
    return TRUE;
}

static void
handle_set_desired_auth_ready (MMBaseModem             *self,
                               GAsyncResult            *res,
                               HandleSetDesiredContext *hctx)
{
    GError *error = NULL;

    if (!mm_base_modem_authorize_finish (self, res, &error) ||
        !handle_set_desired_run (MM_IFACE_MODEM_IMS (self), hctx, &error)) {
        mm_dbus_method_invocation_take_error (hctx->invocation, error);
        handle_set_desired_context_free (hctx);
        return;
    }

    apply_desired (MM_IFACE_MODEM_IMS (self));
    publish (MM_IFACE_MODEM_IMS (self));
    g_dbus_method_invocation_return_value (hctx->invocation, NULL);
    handle_set_desired_context_free (hctx);
}

static gboolean
handle_set_desired (MMIfaceModemIms       *self,
                    GDBusMethodInvocation *invocation,
                    MMImsAccess            access,
                    gboolean               desired)
{
    HandleSetDesiredContext *hctx;

    hctx = g_slice_new0 (HandleSetDesiredContext);
    hctx->invocation = g_object_ref (invocation);
    hctx->access = access;
    hctx->desired = desired;
    mm_base_modem_authorize (MM_BASE_MODEM (self),
                             invocation,
                             MM_AUTHORIZATION_DEVICE_CONTROL,
                             (GAsyncReadyCallback)handle_set_desired_auth_ready,
                             hctx);
    return TRUE;
}

static gboolean
handle_set_volte_desired (MmTuxlingModemIms     *skeleton,
                          GDBusMethodInvocation *invocation,
                          gboolean               desired,
                          MMIfaceModemIms       *self)
{
    return handle_set_desired (self, invocation, MM_IMS_ACCESS_LTE, desired);
}

static gboolean
handle_set_vowifi_desired (MmTuxlingModemIms     *skeleton,
                           GDBusMethodInvocation *invocation,
                           gboolean               desired,
                           MMIfaceModemIms       *self)
{
    return handle_set_desired (self, invocation, MM_IMS_ACCESS_WLAN, desired);
}

/*****************************************************************************/

typedef enum {
    ENABLING_STEP_FIRST,
    ENABLING_STEP_ENABLE_UNSOLICITED_EVENTS,
    ENABLING_STEP_LOAD_CALLS,
    ENABLING_STEP_SET_DESIRED,
    ENABLING_STEP_LOAD_STATUS,
    ENABLING_STEP_LAST
} EnablingStep;

typedef struct {
    EnablingStep step;
} EnablingContext;

gboolean
mm_iface_modem_ims_enable_finish (MMIfaceModemIms  *self,
                                  GAsyncResult     *res,
                                  GError          **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
enable_unsolicited_events_ready (MMIfaceModemIms *self,
                                 GAsyncResult    *res,
                                 GTask           *task)
{
    g_autoptr(GError) error = NULL;

    if (!MM_IFACE_MODEM_IMS_GET_IFACE (self)->enable_unsolicited_events_finish (self, res, &error))
        mm_obj_warn (self, "couldn't enable IMS reports: %s", error->message);
    interface_enabling_step (task);
}

static void
load_calls_ready (MMIfaceModemVoice *self,
                  GAsyncResult      *res,
                  GTask             *task)
{
    /* a failure has been logged there */
    mm_iface_modem_voice_reload_all_calls_finish (self, res, NULL);
    interface_enabling_step (task);
}

static void
enabling_load_status_ready (MMIfaceModemIms *self,
                            GAsyncResult    *res,
                            GTask           *task)
{
    g_autoptr(GError) error = NULL;

    if (!load_status_finish (self, res, &error))
        mm_obj_warn (self, "couldn't load the IMS status: %s", error->message);
    interface_enabling_step (task);
}

static void
interface_enabling_step (GTask *task)
{
    MMIfaceModemIms *self;
    EnablingContext *ectx;
    ImsContext      *ctx;

    /* Don't run new steps if we're cancelled */
    if (g_task_return_error_if_cancelled (task)) {
        g_object_unref (task);
        return;
    }

    self = g_task_get_source_object (task);
    ectx = g_task_get_task_data (task);
    ctx = get_ims_context (self);

    switch (++ectx->step) {
    case ENABLING_STEP_ENABLE_UNSOLICITED_EVENTS:
        ctx->enabled = TRUE;
        if (MM_IFACE_MODEM_IMS_GET_IFACE (self)->enable_unsolicited_events &&
            MM_IFACE_MODEM_IMS_GET_IFACE (self)->enable_unsolicited_events_finish) {
            MM_IFACE_MODEM_IMS_GET_IFACE (self)->enable_unsolicited_events (
                self,
                (GAsyncReadyCallback)enable_unsolicited_events_ready,
                task);
            return;
        }
        ectx->step++;
        /* fall through */

    case ENABLING_STEP_LOAD_CALLS: {
        g_autoptr(MMCallList) list = NULL;

        connect_call_list (self);
        g_object_get (self, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
        if (list &&
            MM_IFACE_MODEM_VOICE_GET_IFACE (self)->load_call_list &&
            MM_IFACE_MODEM_VOICE_GET_IFACE (self)->load_call_list_finish) {
            mm_iface_modem_voice_reload_all_calls (MM_IFACE_MODEM_VOICE (self),
                                                   (GAsyncReadyCallback)load_calls_ready,
                                                   task);
            return;
        }
        ectx->step++;
    } /* fall through */

    case ENABLING_STEP_SET_DESIRED:
        ctx->calls_known = TRUE;
        ctx->applied_known = FALSE;
        apply_desired (self);
        publish (self);
        if (ctx->applying) {
            ctx->enabling_task = task;
            return;
        }
        ectx->step++;
        /* fall through */

    case ENABLING_STEP_LOAD_STATUS:
        load_status (self, (GAsyncReadyCallback)enabling_load_status_ready, task);
        return;

    case ENABLING_STEP_LAST:
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;

    case ENABLING_STEP_FIRST:
    default:
        break;
    }

    g_assert_not_reached ();
}

void
mm_iface_modem_ims_enable (MMIfaceModemIms     *self,
                           GCancellable        *cancellable,
                           GAsyncReadyCallback  callback,
                           gpointer             user_data)
{
    GTask *task;

    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, g_new0 (EnablingContext, 1), g_free);
    interface_enabling_step (task);
}

/*****************************************************************************/

gboolean
mm_iface_modem_ims_disable_finish (MMIfaceModemIms  *self,
                                   GAsyncResult     *res,
                                   GError          **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
disable_unsolicited_events_ready (MMIfaceModemIms *self,
                                  GAsyncResult    *res,
                                  GTask           *task)
{
    GError *error = NULL;

    if (!MM_IFACE_MODEM_IMS_GET_IFACE (self)->disable_unsolicited_events_finish (self, res, &error))
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

void
mm_iface_modem_ims_disable (MMIfaceModemIms     *self,
                            GAsyncReadyCallback  callback,
                            gpointer             user_data)
{
    ImsContext *ctx = get_ims_context (self);
    GTask      *task;

    ctx->enabled = FALSE;
    ctx->calls_known = works_without_radio (self);
    ctx->applied_known = FALSE;
    ctx->apply_again = FALSE;
    ctx->waiting = FALSE;
    ctx->foreign_calls = FALSE;
    forget_registration (self, MM_IMS_REASON_UNKNOWN);

    task = g_task_new (self, NULL, callback, user_data);
    if (MM_IFACE_MODEM_IMS_GET_IFACE (self)->disable_unsolicited_events &&
        MM_IFACE_MODEM_IMS_GET_IFACE (self)->disable_unsolicited_events_finish) {
        MM_IFACE_MODEM_IMS_GET_IFACE (self)->disable_unsolicited_events (
            self,
            (GAsyncReadyCallback)disable_unsolicited_events_ready,
            task);
        return;
    }
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

/*****************************************************************************/

#if defined WITH_SUSPEND_RESUME

gboolean
mm_iface_modem_ims_sync_finish (MMIfaceModemIms  *self,
                                GAsyncResult     *res,
                                GError          **error)
{
    return load_status_finish (self, res, error);
}

void
mm_iface_modem_ims_sync (MMIfaceModemIms     *self,
                         GAsyncReadyCallback  callback,
                         gpointer             user_data)
{
    load_status (self, callback, user_data);
}

#endif

/*****************************************************************************/

void
mm_iface_modem_ims_bind_simple_status (MMIfaceModemIms *self,
                                       MMSimpleStatus  *status)
{
}

gboolean
mm_iface_modem_ims_initialize_finish (MMIfaceModemIms  *self,
                                      GAsyncResult     *res,
                                      GError          **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
check_support_ready (MMIfaceModemIms *self,
                     GAsyncResult    *res,
                     GTask           *task)
{
    static const MMImsStatus not_offered = {
        .supported    = MM_IMS_NO,
        .registration = MM_IMS_NO,
        .voice        = MM_IMS_NO,
        .reason       = MM_IMS_REASON_NOT_SUPPORTED,
    };
    g_autoptr(MmTuxlingModemImsSkeleton)  skeleton = NULL;
    ImsContext                           *ctx = get_ims_context (self);
    gboolean                              can[MM_IMS_ACCESS_N] = { FALSE, FALSE };
    GError                               *error = NULL;
    guint                                 a;

    if (!MM_IFACE_MODEM_IMS_GET_IFACE (self)->check_support_finish (self,
                                                                    res,
                                                                    &can[MM_IMS_ACCESS_LTE],
                                                                    &can[MM_IMS_ACCESS_WLAN],
                                                                    &error)) {
        mm_obj_warn (self, "IMS support check failed: %s", error->message);
        memset (ctx->offered, 0, sizeof (ctx->offered));
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }

    for (a = 0; a < MM_IMS_ACCESS_N; a++) {
        if (ctx->offered[a] && !can[a])
            mm_obj_warn (self, "%s is set for this phone model, but the modem software cannot do it", access_names[a]);
        ctx->offered[a] = ctx->offered[a] && can[a];
        ctx->status[a] = ctx->offered[a] ? (MMImsStatus) { 0 } : not_offered;
    }
    if (!ctx->offered[MM_IMS_ACCESS_LTE] && !ctx->offered[MM_IMS_ACCESS_WLAN]) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED, "voice over IMS not supported");
        g_object_unref (task);
        return;
    }

    ctx->settings_loaded = TRUE; /* also without a card */
    if (!ctx->iccid)
        mm_obj_info (self, "voice over IMS stays off: no SIM card with a readable identifier");

    /* Did we already create it? */
    g_object_get (self, MM_IFACE_MODEM_IMS_DBUS_SKELETON, &skeleton, NULL);
    if (!skeleton) {
        skeleton = MM_TUXLING_MODEM_IMS_SKELETON (mm_tuxling_modem_ims_skeleton_new ());
        g_object_set (self, MM_IFACE_MODEM_IMS_DBUS_SKELETON, skeleton, NULL);
        g_object_connect (skeleton,
                          "signal::handle-set-volte-desired",  G_CALLBACK (handle_set_volte_desired),  self,
                          "signal::handle-set-vowifi-desired", G_CALLBACK (handle_set_vowifi_desired), self,
                          NULL);
    }
    publish (self);
    g_dbus_object_skeleton_add_interface (G_DBUS_OBJECT_SKELETON (self), G_DBUS_INTERFACE_SKELETON (skeleton));

    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

void
mm_iface_modem_ims_initialize (MMIfaceModemIms     *self,
                               GCancellable        *cancellable,
                               GAsyncReadyCallback  callback,
                               gpointer             user_data)
{
    ImsContext *ctx = get_ims_context (self);
    GTask      *task;

    task = g_task_new (self, cancellable, callback, user_data);

    load_settings (self);
    if (!ctx->offered[MM_IMS_ACCESS_LTE] && !ctx->offered[MM_IMS_ACCESS_WLAN]) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                                 "voice over IMS not offered by this phone model or plugin");
        g_object_unref (task);
        return;
    }

    MM_IFACE_MODEM_IMS_GET_IFACE (self)->check_support (self, (GAsyncReadyCallback)check_support_ready, task);
}

void
mm_iface_modem_ims_shutdown (MMIfaceModemIms *self)
{
    g_autoptr(MmTuxlingModemImsSkeleton)  skeleton = NULL;
    ImsContext                           *ctx = get_ims_context (self);
    guint                                 a;

    ctx->enabled = FALSE;
    ctx->calls_known = FALSE;
    ctx->waiting = FALSE;
    ctx->settings_loaded = TRUE;
    memset (ctx->offered, 0, sizeof (ctx->offered));
    for (a = 0; a < MM_IMS_ACCESS_N; a++)
        expiry_stop (ctx, a);

    /* Unexport DBus interface and remove the skeleton */
    g_object_get (self, MM_IFACE_MODEM_IMS_DBUS_SKELETON, &skeleton, NULL);
    if (!skeleton)
        return;
    g_signal_handlers_disconnect_by_data (skeleton, self);
    g_dbus_object_skeleton_remove_interface (G_DBUS_OBJECT_SKELETON (self), G_DBUS_INTERFACE_SKELETON (skeleton));
    g_object_set (self, MM_IFACE_MODEM_IMS_DBUS_SKELETON, NULL, NULL);
}

/*****************************************************************************/

static void
mm_iface_modem_ims_default_init (MMIfaceModemImsInterface *iface)
{
    static gsize initialized = 0;

    if (!g_once_init_enter (&initialized))
        return;

    /* Properties */
    g_object_interface_install_property (
        iface,
        g_param_spec_object (MM_IFACE_MODEM_IMS_DBUS_SKELETON,
                             "IMS DBus skeleton",
                             "DBus skeleton for the IMS interface",
                             MM_TUXLING_TYPE_MODEM_IMS_SKELETON,
                             G_PARAM_READWRITE));

    g_once_init_leave (&initialized, 1);
}
