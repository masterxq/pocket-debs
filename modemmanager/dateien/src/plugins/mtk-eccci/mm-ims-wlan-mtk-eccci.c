/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The modem weighs WLAN against its own radio before it takes a registration
 * over WLAN, and moves its bearers by that. Here ModemManager decides
 * (mm-ims-access.c), so the modem is told just enough to come to the same
 * result: one level that is good and one that is not, never the real one.
 *
 *   AT+EIMSCFG=1,0,1,0,0,1       as for voice over LTE, and Wi-Fi calling
 *   AT+EWFCP=1                   prefer WLAN. 0: mobile network only. Never 3:
 *                                then the modem has no circuit switched calls,
 *                                also not as the last way out
 *   AT+EWIFIEN="wlan0",<0|1>     WLAN on
 *   AT+EWIFIASC="wlan0",<0|1>,...   connected
 *   AT+EWIFIADDR="wlan0",...     its address
 *   AT+EWIFISIGLVL="wlan0",<RSSI>,"<SNR>"
 *
 * Name, access point and address of the WLAN are of no use to the modem and
 * not told: these are neutral ones. None of the settings can be read, and none
 * survives a start of the modem.
 *
 * The WLAN is taken away once before the first use: a ModemManager that ended
 * without a word can have left it.
 *
 * With WLAN in front the modem tries to move every PDN that its APN table allows
 * on WLAN about once a second, in vain, and wakes the phone each time. The one of
 * the internet is not allowed there (PS_NOT_WLAN); the one for IMS on LTE goes as
 * soon as the registration over WLAN stands.
 *
 * The commands go over the channel of the messages: ATD must not wait for them.
 */

#include <config.h>

#include <ModemManager.h>
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-base-modem-at.h"
#include "mm-base-sim.h"
#include "mm-iface-modem.h"
#include "mm-ims-wlan-mtk-eccci.h"
#include "mm-log-object.h"
#include "mm-modem-helpers-mtk-eccci.h"

#define SWITCH_OFF "+EIMSCFG=1,0,0,0,0,1"
#define SWITCH_ON  "+EIMSCFG=1,0,1,0,0,1"
#define SWITCH_TAG "mtk-eccci-ims-switch"

typedef enum {
    STEP_OPERATORS, /* only on the way up */
    STEP_SWITCH,
    STEP_PREFERENCE,
    STEP_ON,
    STEP_CONNECTED,
    STEP_ADDRESS,   /* only on the way up */
    STEP_LEVEL,
    N_STEPS
} Step;

static const struct {
    MMImsWlanMtkEccciState  from; /* on in this state and those above */
    const gchar            *on;
    const gchar            *off;
} steps[N_STEPS] = {
    [STEP_SWITCH]     = { MM_IMS_WLAN_MTK_ECCCI_ALLOWED, SWITCH_ON, SWITCH_OFF },
    [STEP_PREFERENCE] = { MM_IMS_WLAN_MTK_ECCCI_ALLOWED, "+EWFCP=1", "+EWFCP=0" },
    [STEP_ON]         = { MM_IMS_WLAN_MTK_ECCCI_BEHIND, "+EWIFIEN=\"wlan0\",1", "+EWIFIEN=\"wlan0\",0" },
    [STEP_CONNECTED]  = { MM_IMS_WLAN_MTK_ECCCI_BEHIND, "+EWIFIASC=\"wlan0\",1,\"wlan\",\"02:00:00:00:00:01\",\"\",1500",
                          "+EWIFIASC=\"wlan0\",0,\"\",\"\",\"\",0" },
    [STEP_ADDRESS]    = { MM_IMS_WLAN_MTK_ECCCI_BEHIND,
                          "+EWIFIADDR=\"wlan0\",\"192.0.2.10\",\"\",24,,\"192.0.2.1\",\"\",1,\"192.0.2.1\"", NULL },
    [STEP_LEVEL]      = { MM_IMS_WLAN_MTK_ECCCI_FRONT, "+EWIFISIGLVL=\"wlan0\",-50,\"40\"", "+EWIFISIGLVL=\"wlan0\",-95,\"0\"" },
    [STEP_OPERATORS]  = { MM_IMS_WLAN_MTK_ECCCI_ALLOWED, NULL, NULL },
};

struct _MMImsWlanMtkEccci {
    guint                      refs;
    MMBroadbandModemMtkEccci  *modem; /* not a reference, NULL: freed */
    void                    (* done) (gpointer user_data);
    gpointer                   user_data;
    MMImsWlanMtkEccciState     wanted;
    gboolean                   known; /* else a ModemManager before this one can have left something */
    gboolean                   is_on[N_STEPS];
    gboolean                   running;
    Step                       step;
    gboolean                   on;
    gchar                     *operators;
};

static gboolean next (MMImsWlanMtkEccci *self);

static void
unref (MMImsWlanMtkEccci *self)
{
    if (--self->refs)
        return;
    g_free (self->operators);
    g_free (self);
}

const gchar *
mm_ims_wlan_mtk_eccci_switch (MMBroadbandModemMtkEccci *modem)
{
    return g_object_get_data (G_OBJECT (modem), SWITCH_TAG) ? SWITCH_ON : SWITCH_OFF;
}

static gboolean
should_be_on (MMImsWlanMtkEccci *self,
              Step               step)
{
    return self->wanted >= steps[step].from;
}

/* FALSE: nothing to do. Up from the first one, down from the last one. */
static gboolean
find_step (MMImsWlanMtkEccci *self)
{
    gint i;

    for (i = N_STEPS - 1; i >= 0; i--) {
        if (self->is_on[i] && !should_be_on (self, (Step) i)) {
            self->step = (Step) i;
            self->on = FALSE;
            return TRUE;
        }
    }
    for (i = 0; i < N_STEPS; i++) {
        if (!self->is_on[i] && should_be_on (self, (Step) i)) {
            self->step = (Step) i;
            self->on = TRUE;
            return TRUE;
        }
    }
    return FALSE;
}

static MMPortSerialAt *
peek_port (MMBaseModem *modem)
{
    MMPortSerialAt *port = mm_base_modem_peek_port_secondary (modem);

    return port ? port : mm_base_modem_peek_port_primary (modem);
}

static void
command_ready (MMBaseModem       *modem,
               GAsyncResult      *res,
               MMImsWlanMtkEccci *self)
{
    g_autoptr(GError)  error = NULL;
    const gchar       *response = mm_base_modem_at_command_full_finish (modem, res, &error);

    self->running = FALSE;
    if (!self->modem) {
        unref (self);
        return;
    }
    if (self->step == STEP_OPERATORS) {
        if (self->on && !mm_mtk_eccci_ims_operators_are_set (response, self->operators) && peek_port (modem)) {
            g_autofree gchar *cmd = g_strdup_printf ("+ECFGSET=\"mncmcc_whitelist\",\"%s\"", self->operators);

            /* written, and that is all: imsd registers by itself */
            self->on = FALSE;
            self->running = TRUE;
            mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (peek_port (modem)), cmd, 5, FALSE, FALSE, NULL,
                                           (GAsyncReadyCallback) command_ready, self);
            return;
        }
        if (!error)
            g_object_set_data_full (G_OBJECT (modem), MM_IMS_OPERATORS_TAG, g_strdup (self->operators), g_free);
        self->is_on[STEP_OPERATORS] = TRUE;
    } else {
        /* not tried again: then there is no registration, which shows */
        if (error)
            mm_obj_warn (modem, "Wi-Fi calling: AT%s failed: %s",
                         self->on ? steps[self->step].on : steps[self->step].off, error->message);
        self->is_on[self->step] = self->on;
    }
    if (!next (self))
        self->done (self->user_data);
    unref (self);
}

/* The operator of the card, as for a bearer for IMS. FALSE: nothing to ask */
static gboolean
operators_wanted (MMImsWlanMtkEccci *self)
{
    g_autoptr(MMBaseSim) sim = NULL;

    g_object_get (self->modem, MM_IFACE_MODEM_SIM, &sim, NULL);
    g_free (self->operators);
    self->operators = sim ? mm_mtk_eccci_ims_operators (mm_gdbus_sim_get_operator_identifier (MM_GDBUS_SIM (sim))) : NULL;
    return self->operators &&
           g_strcmp0 (g_object_get_data (G_OBJECT (self->modem), MM_IMS_OPERATORS_TAG), self->operators) != 0;
}

/* FALSE: there */
static gboolean
next (MMImsWlanMtkEccci *self)
{
    MMBaseModem    *modem = MM_BASE_MODEM (self->modem);
    MMPortSerialAt *port;
    const gchar    *cmd;

    while (find_step (self)) {
        if (self->step == STEP_SWITCH)
            g_object_set_data (G_OBJECT (modem), SWITCH_TAG, GUINT_TO_POINTER (self->on));
        if (self->step == STEP_OPERATORS)
            cmd = (self->on && operators_wanted (self)) ? "+ECFGGET=\"mncmcc_whitelist\"" : NULL;
        else
            cmd = self->on ? steps[self->step].on : steps[self->step].off;
        /* a level of a WLAN that is about to go is not told */
        if (self->step == STEP_LEVEL && !self->on && self->wanted < MM_IMS_WLAN_MTK_ECCCI_BEHIND)
            cmd = NULL;
        port = peek_port (modem);
        if (!cmd || !port) {
            self->is_on[self->step] = self->on;
            continue;
        }
        self->running = TRUE;
        self->refs++;
        mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (port), cmd, 5, FALSE, FALSE, NULL,
                                       (GAsyncReadyCallback) command_ready, self);
        return TRUE;
    }
    return FALSE;
}

gboolean
mm_ims_wlan_mtk_eccci_is (MMImsWlanMtkEccci      *self,
                          MMImsWlanMtkEccciState  state)
{
    return self->wanted == state && !self->running && !find_step (self);
}

gboolean
mm_ims_wlan_mtk_eccci_set (MMImsWlanMtkEccci      *self,
                           MMImsWlanMtkEccciState  state)
{
    self->wanted = state;
    if (state != MM_IMS_WLAN_MTK_ECCCI_OFF && !self->known) {
        self->known = TRUE;
        self->is_on[STEP_ON] = TRUE;
        self->is_on[STEP_CONNECTED] = TRUE;
    }
    return !self->running && !next (self);
}

MMImsWlanMtkEccci *
mm_ims_wlan_mtk_eccci_new (MMBroadbandModemMtkEccci *modem,
                           void                   (* done) (gpointer user_data),
                           gpointer                  user_data)
{
    MMImsWlanMtkEccci *self = g_new0 (MMImsWlanMtkEccci, 1);

    self->refs = 1;
    self->modem = modem;
    self->done = done;
    self->user_data = user_data;
    return self;
}

void
mm_ims_wlan_mtk_eccci_free (MMImsWlanMtkEccci *self)
{
    self->modem = NULL;
    unref (self);
}
