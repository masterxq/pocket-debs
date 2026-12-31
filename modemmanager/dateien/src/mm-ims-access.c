/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The registration is on one access at any time. To WLAN: the tunnel is made
 * while the registration over LTE goes on, then it moves. To LTE: the tunnel
 * stays until the plugin says that the registration has moved.
 *
 * What is better has to stay so for SETTLE before anything is done, and two
 * moves are at least THROTTLE apart, unless what carries the registration is
 * gone. mm-ims-access-rules.c has the levels and what the provider prefers.
 *
 * Channel to the tunnel service, socket wlan<slot>, see mm-ims-channel.c:
 *
 *   to the service    connect     imsi mcc mnc [imei] apn want=yes|no
 *                                 begins a generation, or changes the wish
 *                     aka-result  id result [res ck ik | auts]
 *   from the service  aka         id app rand autn
 *                     tunnel      state=connecting
 *                                 state=up dev [address] [address6] pcscf mtu epdg
 *                                 state=suspended
 *                                 state=down reason retry
 *
 * The service repeats what failed by itself, as long as the tunnel is wanted.
 */

#include <config.h>

#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <ModemManager.h>
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-context.h"
#include "mm-ims-access.h"
#include "mm-ims-channel.h"
#include "mm-ims-wlan.h"
#include "mm-log-object.h"
#include "mm-modem-helpers.h"

#define TUNNEL_DIRECTORY "/run/imsd-tunnel"
#define BRAKE_FILE       "/run/mm-ims-wlan%u" /* survives a restart, so that a circle of them does not begin a tunnel each time */
#define APN              "ims"
#define SETTLE           2000  /* ms */
#define THROTTLE         10000 /* ms */
#define REGISTER_LIMIT   30    /* seconds without a registration over WLAN */
#define REGISTER_FIRST   12    /* the same if there has been none yet, and LTE has IMS */
#define REFUSED_LIMIT    1     /* the same after the network has said no */
#define SOON             60    /* seconds; what is tried again within them is no failure yet */
#define LEAVE_LIMIT      45    /* seconds until the plugin has left the tunnel */
#define BAR_FIRST        1200  /* seconds an access is left alone after it has failed, doubled each time */
#define BAR_MAX          21600

typedef enum {
    TUNNEL_DOWN,
    TUNNEL_CONNECTING,
    TUNNEL_UP,
    TUNNEL_SUSPENDED
} Tunnel;

struct _MMImsAccessControl {
    MMIfaceModemIms          *modem; /* not a reference */
    const MMImsAccessEvents  *events;
    gpointer                  user_data;
    MMImsChannel             *channel;
    MMImsWlan                *wlan;
    gboolean                  seen; /* the service was connected since start() */
    gboolean                  version_differs;

    /* the card, NULL: Wi-Fi calling is off */
    gchar                    *imsi;
    gchar                    *mcc;
    gchar                    *mnc;
    gchar                    *imei;

    MMImsCell                 cell;
    gboolean                  roaming;
    gint                      rsrp;
    gboolean                  busy;

    MMImsAccess               access;   /* where the registration is or is on its way to */
    gboolean                  leaving;  /* on its way to LTE, the tunnel still carries it */
    guint                     leave_id;
    MMImsAccess               goal;     /* what is better */
    gint64                    goal_since;
    gint64                    moved_at; /* 0: not yet */
    gint64                    barred_until[MM_IMS_ACCESS_N]; /* 0: not */
    guint                     bar_length[MM_IMS_ACCESS_N];
    guint                     slot;
    MMImsBrake                brake;
    gboolean                  counted;  /* the loss of the present tunnel */
    gboolean                  waits;    /* for a steady WLAN, was logged */
    gboolean                  full;     /* too many tunnels, was logged */
    guint                     evaluate_id;
    guint                     timer_id;
    guint                     register_id;

    Tunnel                    tunnel;
    gboolean                  wanted;   /* as the service was told */
    MMImsReason               down;     /* why there is no tunnel */
    gboolean                  again;    /* the service tries it once more soon, for the first time */
    gboolean                  second;   /* no registration over the last one: another try soon, or it was that */
    gchar                    *dev;
    gchar                    *address;
    gchar                    *pcscf;

    MMImsStatus               status;   /* of the registration over WLAN */
    gboolean                  registered; /* since the last move to WLAN */
};

static void evaluate_soon (MMImsAccessControl *self);

/*****************************************************************************/

/* Goes on while the phone sleeps */
static gint64
now_ms (void)
{
    struct timespec now;

    clock_gettime (CLOCK_BOOTTIME, &now);
    return (gint64) now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void
clear_source (guint *id)
{
    if (*id)
        g_source_remove (*id);
    *id = 0;
}

static gboolean
is_on (MMImsAccessControl *self)
{
    return !!self->imsi;
}

static void
bar (MMImsAccessControl *self,
     MMImsAccess         access)
{
    guint *length = &self->bar_length[access];

    /* a tunnel that carries nothing: another one can */
    if (access == MM_IMS_ACCESS_WLAN && !self->second && !*length) {
        self->second = TRUE;
        self->barred_until[access] = now_ms () + SOON * 1000;
        return;
    }
    *length = *length ? MIN (*length * 2, BAR_MAX) : BAR_FIRST;
    self->barred_until[access] = now_ms () + (gint64) *length * 1000;
}

static void
forget_bars (MMImsAccessControl *self)
{
    memset (self->barred_until, 0, sizeof (self->barred_until));
    memset (self->bar_length, 0, sizeof (self->bar_length));
    self->second = FALSE;
}

/*****************************************************************************/
/* A WLAN that comes and goes */

static gchar *
brake_file (MMImsAccessControl *self)
{
    const gchar      *root = mm_context_get_test_ims_root ();
    g_autofree gchar *name = g_strdup_printf (BRAKE_FILE, self->slot);

    return g_strconcat (root ? root : "", name, NULL);
}

/* The card is known by a hash, it is enough to tell it from another one */
static void
save_brake (MMImsAccessControl *self)
{
    g_autofree gchar *file = brake_file (self);
    GString          *text = g_string_new (NULL);
    guint             i;

    g_string_append_printf (text, "%u %u %" G_GINT64_FORMAT, g_str_hash (self->imsi), self->brake.losses, self->brake.last);
    for (i = 0; i < self->brake.n_setups; i++)
        g_string_append_printf (text, " %" G_GINT64_FORMAT, self->brake.setups[i]);
    if (g_file_set_contents (file, text->str, text->len, NULL))
        chmod (file, S_IRUSR | S_IWUSR);
    g_string_free (text, TRUE);
}

static void
load_brake (MMImsAccessControl *self)
{
    g_autofree gchar *file = brake_file (self);
    g_autofree gchar *text = NULL;
    g_auto(GStrv)     words = NULL;
    gint64            now = now_ms ();
    guint             i;

    memset (&self->brake, 0, sizeof (self->brake));
    self->waits = self->full = FALSE;
    if (!g_file_get_contents (file, &text, NULL, NULL))
        return;
    words = g_strsplit (text, " ", -1);
    if (g_strv_length (words) < 3 || g_ascii_strtoull (words[0], NULL, 10) != g_str_hash (self->imsi))
        return;
    self->brake.last = CLAMP (g_ascii_strtoll (words[2], NULL, 10), 0, now);
    for (i = (guint) MIN (g_ascii_strtoull (words[1], NULL, 10), 100); i; i--)
        mm_ims_brake_lost (&self->brake, self->brake.last);
    for (i = g_strv_length (words) - 1; i >= 3; i--)
        mm_ims_brake_setup (&self->brake, CLAMP (g_ascii_strtoll (words[i], NULL, 10), 0, now));
}

/* Whatever was on WLAN is not there any more, or never came to be */
static void
count_loss (MMImsAccessControl *self)
{
    if (self->counted)
        return;
    self->counted = TRUE;
    self->waits = FALSE;
    self->goal_since = now_ms ();
    mm_ims_brake_lost (&self->brake, self->goal_since);
    save_brake (self);
}

/*****************************************************************************/
/* State for the clients */

void
mm_ims_access_control_get_status (MMImsAccessControl *self,
                                  MMImsStatus        *out)
{
    MMImsStatus status = { .supported = self->status.supported, .registration = MM_IMS_NO, .voice = MM_IMS_NO };

    if (!is_on (self))
        status.reason = MM_IMS_REASON_NONE;
    else if ((self->access == MM_IMS_ACCESS_WLAN || self->leaving) && self->tunnel != TUNNEL_DOWN)
        status = self->status;
    else if (self->version_differs)
        status.reason = MM_IMS_REASON_VERSION_MISMATCH;
    else if (!mm_ims_channel_is_connected (self->channel)) {
        if (self->seen)
            status.registration = status.voice = MM_IMS_UNKNOWN;
        status.reason = self->seen ? MM_IMS_REASON_UNKNOWN : MM_IMS_REASON_NOT_SUPPORTED;
    } else if (!mm_ims_wlan_is_there (self->wlan))
        status.reason = MM_IMS_REASON_NO_NETWORK;
    else if (self->barred_until[MM_IMS_ACCESS_WLAN]) {
        status.reason = MM_IMS_REASON_NONE;
        if (!self->bar_length[MM_IMS_ACCESS_WLAN])
            status.registration = MM_IMS_PENDING;
        else
            status.reason = self->status.reason;
    }
    else if (self->goal == MM_IMS_ACCESS_WLAN && self->wanted) {
        status.reason = MM_IMS_REASON_NONE;
        if (self->down == MM_IMS_REASON_NONE || self->again)
            status.registration = MM_IMS_PENDING;
        else
            status.reason = self->down;
    } else
        status.reason = MM_IMS_REASON_NONE; /* over LTE */

    if (status.reason == MM_IMS_REASON_NOT_PROVISIONED)
        status.supported = MM_IMS_NO;
    *out = status;
}

static void
publish (MMImsAccessControl *self)
{
    MMImsStatus status;

    mm_ims_access_control_get_status (self, &status);
    mm_iface_modem_ims_update_status (self->modem, MM_IMS_ACCESS_WLAN, &status);
}

/*****************************************************************************/
/* Orders for the tunnel service */

static void
send_wish (MMImsAccessControl *self)
{
    GString *text = mm_ims_channel_message (self->channel, "connect");

    if (!text)
        return;
    g_string_append_printf (text, "imsi=%s\nmcc=%s\nmnc=%s\napn=" APN "\nwant=%s\n",
                            self->imsi, self->mcc, self->mnc, self->wanted ? "yes" : "no");
    if (self->imei)
        g_string_append_printf (text, "imei=%s\n", self->imei);
    /* No address is wished, though the service would pass on the one of LTE: networks refuse a tunnel with it that they give
     * without. It is of use only to a call that moves. */
    mm_ims_channel_send (self->channel, text);
}

static void
want_tunnel (MMImsAccessControl *self,
             gboolean            wanted)
{
    if (wanted == self->wanted)
        return;
    self->wanted = wanted;
    if (wanted) {
        self->down = MM_IMS_REASON_NONE;
        self->again = FALSE;
        self->counted = FALSE;
    }
    send_wish (self);
}

/*****************************************************************************/
/* What there is to do now */

static gboolean
register_limit_cb (MMImsAccessControl *self)
{
    self->register_id = 0;
    /* nothing better: the service that registers goes on trying */
    if (self->cell == MM_IMS_CELL_NONE)
        return G_SOURCE_REMOVE;
    mm_obj_warn (self->modem, "Wi-Fi calling: no registration over the tunnel");
    mm_ims_access_control_failed (self, MM_IMS_ACCESS_WLAN);
    return G_SOURCE_REMOVE;
}

static void
watch_registration (MMImsAccessControl *self)
{
    if (self->access != MM_IMS_ACCESS_WLAN || self->tunnel != TUNNEL_UP || self->status.registration == MM_IMS_YES)
        clear_source (&self->register_id);
    else if (!self->register_id)
        self->register_id = g_timeout_add_seconds ((self->cell == MM_IMS_CELL_IMS && !self->registered) ? REGISTER_FIRST : REGISTER_LIMIT,
                                                   (GSourceFunc) register_limit_cb, self);
}

static void
left (MMImsAccessControl *self)
{
    clear_source (&self->leave_id);
    self->leaving = FALSE;
    self->status.registration = MM_IMS_NO;
    self->status.voice = MM_IMS_NO;
}

/* Nothing of the registration over the tunnel is left */
static void
leave_now (MMImsAccessControl *self)
{
    left (self);
    self->events->move (MM_IMS_ACCESS_LTE, NULL, TRUE, self->user_data);
}

static gboolean
leave_limit_cb (MMImsAccessControl *self)
{
    self->leave_id = 0;
    leave_now (self);
    evaluate_soon (self);
    return G_SOURCE_REMOVE;
}

static void
move (MMImsAccessControl *self,
      MMImsAccess         access)
{
    MMImsTunnel tunnel = { .dev = self->dev, .address = self->address, .pcscf = self->pcscf };
    gboolean    gone = self->tunnel != TUNNEL_UP;
    MMImsStatus before = self->status;

    self->access = access;
    self->moved_at = now_ms ();
    left (self);
    if (access == MM_IMS_ACCESS_WLAN) {
        self->status.registration = MM_IMS_PENDING;
        self->status.reason = MM_IMS_REASON_NONE;
        self->registered = FALSE;
        clear_source (&self->register_id);
        mm_obj_info (self->modem, "Wi-Fi calling: the registration goes to WLAN");
    } else {
        self->leaving = !gone;
        if (self->leaving) {
            /* it is still there */
            self->status = before;
            self->leave_id = g_timeout_add_seconds (LEAVE_LIMIT, (GSourceFunc) leave_limit_cb, self);
        }
        mm_obj_info (self->modem, "Wi-Fi calling: the registration goes to LTE%s", gone ? ", the tunnel is gone" : "");
    }
    self->events->move (access, access == MM_IMS_ACCESS_WLAN ? &tunnel : NULL, gone, self->user_data);
}

static MMImsAccess
choose (MMImsAccessControl *self,
        gint64              now)
{
    MMImsSituation situation = {
        .preference = mm_ims_access_rules_preference (self->mcc, self->mnc, self->roaming),
        .access     = self->access,
        .wlan       = mm_ims_wlan_is_there (self->wlan),
        .wlan_rssi  = mm_ims_wlan_get_rssi (self->wlan),
        .cell       = self->cell,
        .lte_rsrp   = self->rsrp,
    };
    guint a;

    /* gone for a moment, and nothing else is there */
    if (!situation.wlan && situation.cell == MM_IMS_CELL_NONE && self->tunnel == TUNNEL_SUSPENDED)
        return self->access;
    for (a = 0; a < MM_IMS_ACCESS_N; a++)
        if (self->barred_until[a] && self->barred_until[a] <= now)
            self->barred_until[a] = 0;
    if (self->barred_until[MM_IMS_ACCESS_WLAN] && situation.cell != MM_IMS_CELL_NONE)
        return MM_IMS_ACCESS_LTE;
    if (self->barred_until[MM_IMS_ACCESS_LTE] && situation.cell == MM_IMS_CELL_IMS)
        situation.cell = MM_IMS_CELL_VOICE;
    return mm_ims_access_rules_choose (&situation);
}

static gboolean
timer_cb (MMImsAccessControl *self)
{
    self->timer_id = 0;
    evaluate_soon (self);
    return G_SOURCE_REMOVE;
}

/* Only one timer, for the next time something is due; it does not wake the phone */
static void
come_back (MMImsAccessControl *self,
           gint64              ms)
{
    clear_source (&self->timer_id);
    self->timer_id = g_timeout_add ((guint) CLAMP (ms, 1, G_MAXINT), (GSourceFunc) timer_cb, self);
}

/* When WLAN can be used, 0: now */
static gint64
brake_until (MMImsAccessControl *self,
             gint64              now)
{
    gboolean alone = self->cell != MM_IMS_CELL_IMS || self->barred_until[MM_IMS_ACCESS_LTE];
    guint    hold = mm_ims_brake_hold (&self->brake, now, alone);
    gint64   until = hold ? self->goal_since + hold : 0;
    gint64   full = self->tunnel == TUNNEL_DOWN ? mm_ims_brake_full (&self->brake, now, alone) : 0;

    if (until > now && !self->waits)
        mm_obj_info (self->modem, "Wi-Fi calling: WLAN was lost %u times, it has to be steady for %u s now", self->brake.losses, hold / 1000);
    self->waits = until > now;
    if (full && !self->full)
        mm_obj_warn (self->modem, "Wi-Fi calling: too many tunnels within an hour, the next one in %u s", (guint) ((full - now) / 1000));
    self->full = !!full;
    return MAX (until, full);
}

static gboolean
wlan_is_poor (MMImsAccessControl *self)
{
    gint rssi = mm_ims_wlan_get_rssi (self->wlan);

    return !mm_ims_wlan_is_there (self->wlan) || (rssi && rssi < MM_IMS_WLAN_POOR);
}

static void
evaluate (MMImsAccessControl *self)
{
    gint64      now = now_ms ();
    gint64      due = 0;
    gint64      brake;
    MMImsAccess goal;

    clear_source (&self->timer_id);
    if (!is_on (self))
        return;

    /* what carried the registration is gone, also in a call */
    if (self->access == MM_IMS_ACCESS_WLAN && (self->tunnel == TUNNEL_DOWN || self->tunnel == TUNNEL_CONNECTING))
        move (self, MM_IMS_ACCESS_LTE);
    else if (self->leaving && (self->tunnel == TUNNEL_DOWN || self->tunnel == TUNNEL_CONNECTING))
        leave_now (self);
    if (self->busy) {
        /* some networks take the bearer for IMS over LTE away when a tunnel comes, and the call with it */
        if (self->access == MM_IMS_ACCESS_LTE && self->tunnel != TUNNEL_UP)
            want_tunnel (self, FALSE);
        publish (self);
        return;
    }

    goal = choose (self, now);
    if (goal != self->goal) {
        self->goal = goal;
        self->goal_since = now;
    }
    if (goal != self->access) {
        due = self->goal_since + SETTLE;
        /* no hurry, unless there is nothing to lose */
        if (self->moved_at && (self->access == MM_IMS_ACCESS_WLAN ? self->tunnel == TUNNEL_UP : self->cell != MM_IMS_CELL_NONE))
            due = MAX (due, self->moved_at + THROTTLE);
        /* it has failed there */
        if (self->access == MM_IMS_ACCESS_WLAN && self->barred_until[MM_IMS_ACCESS_WLAN])
            due = 0;
        if (goal == MM_IMS_ACCESS_WLAN && self->tunnel != TUNNEL_UP) {
            brake = brake_until (self, now);
            if (brake > now) {
                due = MAX (due, brake);
                if (!self->leaving)
                    want_tunnel (self, FALSE);
            }
        }
    }
    if (goal == MM_IMS_ACCESS_LTE && due <= now && self->wanted && !self->leaving && wlan_is_poor (self))
        count_loss (self);
    if (due > now)
        come_back (self, due - now);
    else if (goal == MM_IMS_ACCESS_WLAN) {
        want_tunnel (self, TRUE);
        if (self->access != goal && self->tunnel == TUNNEL_UP)
            move (self, goal);
    } else if (self->access != goal)
        move (self, goal);
    else if (!self->leaving)
        want_tunnel (self, FALSE);
    if (!self->timer_id && (self->barred_until[0] || self->barred_until[1]))
        come_back (self, MAX (self->barred_until[0], self->barred_until[1]) - now);
    watch_registration (self);
    publish (self);
}

static gboolean
evaluate_cb (MMImsAccessControl *self)
{
    self->evaluate_id = 0;
    evaluate (self);
    return G_SOURCE_REMOVE;
}

static void
evaluate_soon (MMImsAccessControl *self)
{
    if (!self->evaluate_id)
        self->evaluate_id = g_idle_add ((GSourceFunc) evaluate_cb, self);
}

static void
wlan_changed (gpointer user_data)
{
    MMImsAccessControl *self = user_data;

    /* what failed in one WLAN can work in the next one */
    if (!mm_ims_wlan_is_there (self->wlan)) {
        forget_bars (self);
        mm_ims_brake_away (&self->brake, now_ms ());
    }
    else if (self->cell == MM_IMS_CELL_IMS &&
             mm_ims_access_rules_preference (self->mcc, self->mnc, self->roaming) != MM_IMS_PREFER_WLAN)
        self->events->measure (self->user_data);
    evaluate_soon (self);
}

/*****************************************************************************/
/* What the tunnel service says */

static void
tunnel_gone (MMImsAccessControl *self,
             MMImsReason         reason)
{
    if ((self->tunnel == TUNNEL_UP || self->tunnel == TUNNEL_SUSPENDED) && self->wanted)
        count_loss (self);
    self->tunnel = TUNNEL_DOWN;
    self->down = reason;
    g_clear_pointer (&self->dev, g_free);
    g_clear_pointer (&self->address, g_free);
    g_clear_pointer (&self->pcscf, g_free);
}

static gboolean
parse_reason (const gchar *str,
              MMImsReason *reason)
{
    static const struct {
        const gchar *name;
        MMImsReason  reason;
    } reasons[] = {
        { "none",                  MM_IMS_REASON_NONE },
        { "timeout",               MM_IMS_REASON_TIMEOUT },
        { "error",                 MM_IMS_REASON_ERROR },
        { "not-provisioned",       MM_IMS_REASON_NOT_PROVISIONED },
        { "no-network",            MM_IMS_REASON_NO_NETWORK },
        { "epdg-unreachable",      MM_IMS_REASON_EPDG_UNREACHABLE },
        { "sim-rejected",          MM_IMS_REASON_SIM_REJECTED },
        { "registration-rejected", MM_IMS_REASON_REGISTRATION_REJECTED },
        { "tunnel-lost",           MM_IMS_REASON_TUNNEL_LOST },
    };
    guint i;

    for (i = 0; str && i < G_N_ELEMENTS (reasons); i++) {
        if (g_str_equal (reasons[i].name, str)) {
            *reason = reasons[i].reason;
            return TRUE;
        }
    }
    return FALSE;
}

/* The P-CSCFs of one family; both have to be of the family of the address */
static gchar *
pcscf_of_family (const gchar *list,
                 gboolean     ipv6)
{
    GString       *out = g_string_new (NULL);
    g_auto(GStrv)  all = g_strsplit (list ? list : "", ",", -1);
    guint          i;

    for (i = 0; all[i]; i++)
        if (all[i][0] && !!strchr (all[i], ':') == ipv6)
            g_string_append_printf (out, "%s%s", out->len ? "," : "", all[i]);
    return g_string_free (out, !out->len);
}

static const gchar *
take_tunnel (MMImsAccessControl *self,
             const MMImsMessage *m)
{
    const gchar *state = mm_ims_message_get (m, "state");

    if (g_strcmp0 (state, "connecting") == 0) {
        if (self->tunnel != TUNNEL_CONNECTING) {
            mm_ims_brake_setup (&self->brake, now_ms ());
            save_brake (self);
        }
        tunnel_gone (self, self->down);
        self->tunnel = TUNNEL_CONNECTING;
    } else if (g_strcmp0 (state, "suspended") == 0) {
        if (self->tunnel != TUNNEL_UP)
            return NULL;
        self->tunnel = TUNNEL_SUSPENDED;
        if (self->access == MM_IMS_ACCESS_WLAN)
            self->events->carries (FALSE, self->user_data);
    } else if (g_strcmp0 (state, "up") == 0) {
        const gchar      *dev = mm_ims_message_get (m, "dev");
        const gchar      *address = mm_ims_message_get (m, "address6");
        const gchar      *list = mm_ims_message_get (m, "pcscf");
        g_autofree gchar *pcscf = address ? pcscf_of_family (list, TRUE) : NULL;
        gboolean          same;

        if (!pcscf) {
            address = mm_ims_message_get (m, "address");
            pcscf = address ? pcscf_of_family (list, FALSE) : NULL;
        }
        if (!dev || !dev[0])
            return "a wrong value in tunnel";
        if (!pcscf) {
            mm_obj_warn (self->modem, "Wi-Fi calling: the gateway names no P-CSCF for its address");
            tunnel_gone (self, MM_IMS_REASON_ERROR);
            bar (self, MM_IMS_ACCESS_WLAN);
            self->status.reason = MM_IMS_REASON_ERROR;
            evaluate_soon (self);
            return NULL;
        }
        same = g_strcmp0 (dev, self->dev) == 0 && g_strcmp0 (address, self->address) == 0 && g_strcmp0 (pcscf, self->pcscf) == 0;
        if (self->tunnel == TUNNEL_UP && same)
            return NULL;
        g_free (self->dev);
        g_free (self->address);
        g_free (self->pcscf);
        self->dev = g_strdup (dev);
        self->address = g_strdup (address);
        self->pcscf = g_steal_pointer (&pcscf);
        self->tunnel = TUNNEL_UP;
        self->down = MM_IMS_REASON_NONE;
        self->again = FALSE;
        self->counted = FALSE;
        if (self->access == MM_IMS_ACCESS_WLAN) {
            if (same)
                self->events->carries (TRUE, self->user_data);
            else
                move (self, MM_IMS_ACCESS_WLAN);
        }
    } else if (g_strcmp0 (state, "down") == 0) {
        const gchar *retry = mm_ims_message_get (m, "retry");
        guint        seconds = 0;
        gboolean     first = self->down == MM_IMS_REASON_NONE;
        MMImsReason  reason;

        if (!parse_reason (mm_ims_message_get (m, "reason"), &reason) || (retry && !mm_get_uint_from_str (retry, &seconds)))
            return "a wrong value in tunnel";
        tunnel_gone (self, reason);
        self->again = first && seconds && seconds <= SOON;
    } else
        return "a wrong value in tunnel";
    evaluate_soon (self);
    return NULL;
}

static const gchar *
channel_message (const MMImsMessage *m,
                 gboolean            current,
                 gpointer            user_data)
{
    MMImsAccessControl *self = user_data;

    if (g_str_equal (m->type, "aka")) {
        const gchar *app;
        const gchar *rand;
        const gchar *autn;
        guint64      id;

        if (!mm_ims_message_get_aka (m, &id, &app, &rand, &autn))
            return "a wrong value in aka";
        if (!current)
            return NULL;
        if (g_str_equal (app, "usim"))
            self->events->challenge (id, rand, autn, self->user_data);
        else
            mm_ims_channel_send_aka (self->channel, id, "no-app", NULL, NULL, NULL, NULL);
        return NULL;
    }
    if (g_str_equal (m->type, "tunnel"))
        return current ? take_tunnel (self, m) : NULL;
    return "a message of an unknown type";
}

static void
channel_connected (const MMImsMessage *hello,
                   gpointer            user_data)
{
    MMImsAccessControl *self = user_data;

    self->seen = TRUE;
    self->version_differs = FALSE;
    /* a tunnel that stood meanwhile is taken over by the service, which says so */
    send_wish (self);
    evaluate_soon (self);
}

/* The device of the tunnel goes with the process */
static void
channel_disconnected (gpointer user_data)
{
    MMImsAccessControl *self = user_data;

    tunnel_gone (self, MM_IMS_REASON_TUNNEL_LOST);
    evaluate_soon (self);
}

static void
channel_version_differs (gpointer user_data)
{
    MMImsAccessControl *self = user_data;

    self->version_differs = TRUE;
    evaluate_soon (self);
}

static const MMImsChannelKind kind = {
    .magic           = "imsd-tunnel",
    .socket          = "wlan",
    .service         = "tunnel service",
    .connected       = channel_connected,
    .disconnected    = channel_disconnected,
    .version_differs = channel_version_differs,
    .message         = channel_message,
};

/*****************************************************************************/

gboolean
mm_ims_access_control_available (void)
{
    const gchar      *root = mm_context_get_test_ims_root ();
    g_autofree gchar *directory = g_build_filename (root ? root : "/", TUNNEL_DIRECTORY, NULL);

    return mm_ims_channel_available () && g_file_test (directory, G_FILE_TEST_IS_DIR);
}

void
mm_ims_access_control_start (MMImsAccessControl *self,
                             const gchar        *imsi,
                             const gchar        *mcc,
                             const gchar        *mnc,
                             const gchar        *imei)
{
    g_autoptr(GError) error = NULL;

    if (is_on (self))
        return;
    self->imsi = g_strdup (imsi);
    self->mcc = g_strdup (mcc);
    self->mnc = g_strdup (mnc);
    self->imei = g_strdup (imei);
    self->access = self->goal = MM_IMS_ACCESS_LTE;
    self->goal_since = now_ms ();
    self->moved_at = 0;
    self->seen = FALSE;
    self->down = MM_IMS_REASON_NONE;
    memset (&self->status, 0, sizeof (self->status));
    forget_bars (self);
    load_brake (self);
    mm_ims_channel_begin_generation (self->channel);
    if (!mm_ims_channel_open (self->channel, &error))
        mm_obj_warn (self->modem, "Wi-Fi calling: no channel to the tunnel service: %s", error->message);
    self->wlan = mm_ims_wlan_new (self->modem, wlan_changed, self);
    evaluate_soon (self);
}

void
mm_ims_access_control_stop (MMImsAccessControl *self)
{
    if (!is_on (self))
        return;
    want_tunnel (self, FALSE);
    clear_source (&self->evaluate_id);
    clear_source (&self->timer_id);
    clear_source (&self->register_id);
    clear_source (&self->leave_id);
    self->leaving = FALSE;
    self->access = self->goal = MM_IMS_ACCESS_LTE;
    g_clear_pointer (&self->wlan, mm_ims_wlan_free);
    g_clear_pointer (&self->imsi, g_free);
    g_clear_pointer (&self->mcc, g_free);
    g_clear_pointer (&self->mnc, g_free);
    g_clear_pointer (&self->imei, g_free);
    mm_ims_channel_close (self->channel);
    mm_ims_channel_end_generation (self->channel);
    tunnel_gone (self, MM_IMS_REASON_NONE);
    clear_source (&self->evaluate_id);
    publish (self);
}

void
mm_ims_access_control_set_cell (MMImsAccessControl *self,
                                MMImsCell           cell,
                                gboolean            roaming,
                                gint                rsrp)
{
    if (cell == self->cell && roaming == self->roaming && rsrp == self->rsrp)
        return;
    self->cell = cell;
    self->roaming = roaming;
    self->rsrp = rsrp;
    evaluate_soon (self);
}

gboolean
mm_ims_access_control_is_coming (MMImsAccessControl *self)
{
    return is_on (self) && self->access == MM_IMS_ACCESS_LTE && !self->leaving && self->wanted &&
           (self->tunnel == TUNNEL_CONNECTING || self->tunnel == TUNNEL_UP);
}

void
mm_ims_access_control_set_busy (MMImsAccessControl *self,
                                gboolean            busy)
{
    if (busy == self->busy)
        return;
    self->busy = busy;
    evaluate_soon (self);
}

void
mm_ims_access_control_moved (MMImsAccessControl *self,
                             MMImsAccess         access)
{
    if (access != self->access || access == MM_IMS_ACCESS_WLAN)
        return;
    left (self);
    evaluate_soon (self);
}

gboolean
mm_ims_access_control_failed (MMImsAccessControl *self,
                              MMImsAccess         access)
{
    gboolean before = !!self->barred_until[access];
    gboolean stays = FALSE;

    if (!is_on (self) || access != self->access)
        return FALSE;
    bar (self, access);
    if (access == MM_IMS_ACCESS_WLAN) {
        count_loss (self);
        if (self->status.reason == MM_IMS_REASON_NONE || self->status.reason == MM_IMS_REASON_UNKNOWN)
            self->status.reason = MM_IMS_REASON_TIMEOUT;
    } else if (self->leaving) {
        stays = self->tunnel == TUNNEL_UP && !before;
        if (!stays)
            left (self);
        else {
            clear_source (&self->leave_id);
            self->leaving = FALSE;
            self->access = MM_IMS_ACCESS_WLAN;
            self->moved_at = now_ms ();
        }
    }
    evaluate_soon (self);
    return stays;
}

void
mm_ims_access_control_status (MMImsAccessControl *self,
                              const MMImsStatus  *status)
{
    MMImsAnswer supported = self->status.supported;

    if (!is_on (self) || (self->access != MM_IMS_ACCESS_WLAN && !self->leaving))
        return;
    self->status = *status;
    self->status.supported = supported;
    if (status->registration == MM_IMS_YES) {
        self->status.supported = MM_IMS_YES;
        self->barred_until[MM_IMS_ACCESS_WLAN] = 0;
        self->bar_length[MM_IMS_ACCESS_WLAN] = 0;
        self->second = FALSE;
        self->registered = TRUE;
    } else if (status->registration == MM_IMS_NO && status->reason == MM_IMS_REASON_REGISTRATION_REJECTED &&
               self->access == MM_IMS_ACCESS_WLAN && self->cell == MM_IMS_CELL_IMS) {
        /* no use in waiting while LTE has IMS */
        clear_source (&self->register_id);
        self->register_id = g_timeout_add_seconds (REFUSED_LIMIT, (GSourceFunc) register_limit_cb, self);
    }
    watch_registration (self);
    publish (self);
}

void
mm_ims_access_control_answer (MMImsAccessControl *self,
                              guint64             id,
                              const gchar        *result,
                              const gchar        *res,
                              const gchar        *ck,
                              const gchar        *ik,
                              const gchar        *auts)
{
    mm_ims_channel_send_aka (self->channel, id, result, res, ck, ik, auts);
}

MMImsAccessControl *
mm_ims_access_control_new (MMIfaceModemIms          *modem,
                           guint                     slot,
                           const MMImsAccessEvents  *events,
                           gpointer                  user_data)
{
    MMImsAccessControl *self = g_new0 (MMImsAccessControl, 1);

    self->modem = modem;
    self->events = events;
    self->user_data = user_data;
    self->slot = slot;
    self->channel = mm_ims_channel_new (&kind, slot, modem, self);
    return self;
}

void
mm_ims_access_control_free (MMImsAccessControl *self)
{
    mm_ims_access_control_stop (self);
    clear_source (&self->evaluate_id);
    mm_ims_channel_free (self->channel);
    g_free (self);
}
