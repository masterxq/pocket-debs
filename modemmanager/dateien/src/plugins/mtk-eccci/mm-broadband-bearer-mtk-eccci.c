/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Bearer of the MediaTek modem of the MT6785 behind the ECCCI driver.
 *
 * Data PDNs are not set up with +CGDCONT/+CGACT but with the MediaTek PDN
 * commands, in the order the modem expects them:
 *
 *   1. APN table, only for an APN other than the attach APN of the SIM (an
 *      empty APN means the attach APN): the attach APN entry and one for this APN
 *      (see mm-broadband-modem-mtk-eccci.c), only when that changed:
 *        AT+EAPNLOCK=1
 *        AT+EAPNSET
 *        AT+EAPNSET="<apn>",1,"<user>","<password>"
 *        AT+EAPNSET="<apn>",2,"type=default;protocol=<P>;roaming_protocol=<P>;authtype=<a>;..."
 *        AT+EAPNLOCK=0
 *      For the attach APN the PDN type is the one of its table entry: the
 *      table is not rewritten for another IP family (NetworkManager retries
 *      a failed IPv4v6 connection with IPv4 and then IPv6 only), an IP
 *      family the entry does not have is refused without any AT command.
 *   1a. When the modem is not attached for packet service (e.g. during and
 *      shortly after a call that fell back to 2G), wait for the attach.
 *   2. AT+EDALLOW=1: without it every activation fails with
 *      +CME ERROR: 5745. Its query form must never be sent, it leaves the
 *      AT channel unusable until the modem restarts.
 *   3. AT+EAPNACT=1,"<apn>","default",0,,"dnn=<apn>",,0 (short form
 *      AT+EAPNACT=1,"<apn>","default",0 when the long one is a syntax
 *      error); "+CGEV: ME PDN ACT <aid>[,...]" comes with the answer.
 *      A refusal while the modem is not attached for packet service is
 *      retried once after the attach.
 *   4. AT+EPDN=<aid>,"ifst",<class + 16> (class 1 IP, 2 IPV6, 4 IPV4V6),
 *      which may answer +EPDN: <aid>,"new",<rat>,<transIntfId>,<mtu>,<type>
 *      or +EPDN: <aid>,"update",<transIntfId>,<type>. Use the interface
 *      report or a fresh driver indication. Dual SIM: the interface report
 *      (+EIF) comes on the network channel of the data SIM's modem object
 *      (see mm-broadband-modem-mtk-eccci.c, "Network channels"), usually
 *      before the answer to AT+EAPNACT; without it after a short wait, this
 *      step as in single SIM mode. The interface commands (AT+EIF) go on
 *      the network command channel there.
 *   5. Addresses from AT+EPDN=<aid>,"addr", AT+CGPADDR=<aid> or
 *      AT+CGCONTRDP=<aid>, whichever has them; DNS servers (and a gateway)
 *      from AT+CGCONTRDP=<aid>.
 *
 * Disconnection is AT+EAPNACT=0,<aid>,1 (fallback AT+CGACT=0,<aid>). The
 * <aid> is the bearer's profile id, so the generic "+CGEV: NW/ME PDN DEACT"
 * handling of MMBroadbandModem reports a network side disconnection.
 *
 * "+CGEV: ME PDN DEACT" only comes on the channel that sent the deactivation,
 * and while the system sleeps ModemManager turns +CGEV off (+CGEREP=0, the
 * modem drops the reports). When a PDN goes down, the modem also sends
 * "+EIF: <id>, ifdown" for its interface on the network channel: that
 * disconnects the bearer using the interface. After a resume the bearer
 * checks with AT+CGACT? that its PDN is still active.
 *
 * A bearer for IMS (APN type ims) is a second PDN next to the one for the
 * internet, on the data SIM or on the other one:
 *
 *   - an APN of its own, with a table entry of the type ims that stays next
 *     to the entry of the internet bearer,
 *   - no AT+EDALLOW: the modem exempts exactly the type ims from the
 *     permission, and asking for it would take data from the other SIM,
 *   - AT+EIMSCFG=1,0,0,0,0,1 instead: voice over LTE on, for this SIM, and
 *     with the last field IMS itself in the modem, which else has no part in
 *     a call: it never asks its host for a registration (+EIMS: 0). The
 *     modem refuses the type ims without it (+CME ERROR: 5873) and has it off
 *     after each start. It cannot be read, so it is sent before every
 *     activation; without a change it does nothing. Never sent with 0,
 *   - before that AT+ECFGSET="mncmcc_whitelist","...": the modem registers
 *     only at a few operators and at those in this setting. It is kept for the
 *     SIM slot, not for the card, so it is compared with the operator of the
 *     card (AT+ECFGGET), once for each modem object, and written when it is
 *     another one,
 *   - AT+EAPNACT=1,"<apn>","ims",0,,"dnn=<apn>",,0,
 *   - the P-CSCF addresses from AT+CGCONTRDP=<aid>, given as additional items
 *     "pcscf1", "pcscf2", ... in the Ip4Config and Ip6Config properties. They
 *     are no DNS servers and no routes; those are up to the IMS service,
 *   - its net device never gets a default route from the kernel, from before
 *     the activation until the PDN is gone (mm-ims-netdev-mtk-eccci.c).
 *
 * Once a bearer for IMS was used, two PDNs can be set up at the same time, on
 * two SIMs, with their reports in any order. A PDN id only means something
 * together with the SIM (both can have PDN 1) and is used again after a
 * release, and the interface reports name neither. Every bearer, also the one
 * for the internet, then proves what belongs to it before it uses it
 * ("strict"):
 *
 *   - the PDN id is the one whose APN is the requested one, asked on the
 *     channel of the SIM; the modem has an APN active only once per SIM,
 *   - the interface is the one reported with the addresses of that PDN, IP
 *     families included, during its activation; a bearer for IMS gives way if
 *     that does not tell it from another one, and does not take the driver's
 *     word,
 *   - what could not be proven is neither used nor released. The PDN is then
 *     released by the next attempt, see "Identify a PDN by its APN",
 *   - a report that a PDN id is gone is checked: it can be about the PDN that
 *     had the id before.
 *
 * Without a bearer for IMS all commands are the ones above.
 *
 * The net device is RAWIP without ARP: IPv4 is static (/32 unless the modem
 * reports a mask), IPv6 is SLAAC with the interface identifier of the
 * address the modem reports (given as link-local address).
 *
 * Based on mm-plugin-mtk-ccci from plinius-mainline (GPL-2.0-or-later).
 * Copyright (C) 2026 Jan Benedikt <karagos01@gmail.com>
 * Copyright (C) 2026 lisbon port
 */

#include <config.h>

#include <stdlib.h>
#include <string.h>

#include <gio/gio.h>

#include <ModemManager.h>
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-broadband-bearer-mtk-eccci.h"
#include "mm-broadband-modem-mtk-eccci.h"
#include "mm-base-modem-at.h"
#include "mm-base-sim.h"
#include "mm-iface-modem.h"
#include "mm-iface-modem-3gpp.h"
#include "mm-log-object.h"
#include "mm-log.h"
#include "mm-modem-helpers.h"
#include "mm-modem-helpers-mtk-eccci.h"
/* MMBind (logging/ownership of the bearer) exists since ModemManager 1.25 */
#if MM_CHECK_VERSION (1, 25, 0)
# include "mm-bind.h"
#endif

#define EAPNACT_TIMEOUT   60  /* seconds */
#define DEACT_TIMEOUT     30  /* seconds */
#define AID_WAIT_MS       250
#define AID_WAIT_TRIES    20  /* 5 s for a +CGEV after the OK */
#define EIF_WAIT_MS       250
#define EIF_WAIT_TRIES    8   /* dual SIM: 2 s for a +EIF on the network channel after the OK */
#define DEFAULT_MTU       1500
/* waits for the packet service attach, 10 s each */
#define IN_PROGRESS_WAIT_MS 500
#define IN_PROGRESS_TRIES   10 /* 5 s for the modem to finish its own PDN procedure */
/* data of the modem object: the operators for IMS its setting is known to have */
#define IMS_OPERATORS_TAG "mtk-eccci-ims-operators"
/* voice over LTE and IMS in the modem on; video, both over Wi-Fi and SMS over IMS off */
#define IMS_SWITCH        "+EIMSCFG=1,0,0,0,0,1"
#define ATTACH_WAITS_BEFORE 3
#define ATTACH_WAITS_RETRY  6
/* the APN table is written by another bearer */
#define TABLE_WAIT_MS       50
/* ccmni0 to ccmni<n - 1> */
#define NET_PORTS           8

struct _MMBroadbandBearerMtkEccciPrivate {
    gint aid;    /* active PDN, -1: none */
    guint ebi;   /* EPS bearer identity of that PDN, 0: not reported */
    gint eif_id; /* interface id from +EIF of that PDN, -1: none */
    gint released_eif_id; /* interface of the last PDN this bearer deactivated, -1: none */

    gboolean   ims;            /* APN type ims */
    gchar     *apn;            /* requested for the PDN */
    gchar     *pdn_apn;        /* ... and as the modem reports it, NULL: not read */
    gint       pending_eif_id; /* strict: interface of the PDN being set up, -1: none */
    gboolean   pending_down;   /* ... and it went down again */
    GPtrArray *pcscf4;         /* of the active PDN */
    GPtrArray *pcscf6;
    gboolean   down_verified;  /* the PDN is known to be gone */
    guint      generation;     /* counts the connections */
    MMImsNetdevMtkEccci *netdev; /* ims: of the PDN being set up or active */
    GPtrArray *candidates;     /* ims: net devices, until it is known which one it is */
};

G_DEFINE_TYPE_WITH_PRIVATE (MMBroadbandBearerMtkEccci, mm_broadband_bearer_mtk_eccci, MM_TYPE_BROADBAND_BEARER)

/*****************************************************************************/
/* Address helpers */

/* fe80:: plus the interface identifier (lower 64 bits) of addr */
static gchar *
ipv6_link_local_from (const gchar *addr)
{
    g_autoptr(GInetAddress) a = NULL;
    g_autoptr(GInetAddress) ll = NULL;
    guint8                  bytes[16];
    guint                   i;
    gboolean                any = FALSE;

    a = g_inet_address_new_from_string (addr);
    if (!a || g_inet_address_get_family (a) != G_SOCKET_FAMILY_IPV6)
        return NULL;
    memcpy (bytes, g_inet_address_to_bytes (a), 16);
    for (i = 8; i < 16; i++)
        any |= (bytes[i] != 0);
    if (!any)
        return NULL;
    bytes[0] = 0xfe;
    bytes[1] = 0x80;
    memset (&bytes[2], 0, 6);
    ll = g_inet_address_new_from_bytes (bytes, G_SOCKET_FAMILY_IPV6);
    return g_inet_address_to_string (ll);
}

static gboolean
cid_matches (const gchar *field,
             gint         aid)
{
    guint cid;

    return field && mm_get_uint_from_str (field, &cid) && aid >= 0 && cid == (guint) aid;
}

/* "+CGEV: ME PDN ACT <aid>" inside a response, -1 if none */
static gint
parse_pdn_act (const gchar *response)
{
    g_autoptr(GRegex)     r = NULL;
    g_autoptr(GMatchInfo) match_info = NULL;
    guint                 aid = 0;

    r = g_regex_new ("\\+CGEV:\\s*ME PDN ACT\\s*(\\d+)", G_REGEX_RAW, 0, NULL);
    g_assert (r);
    if (g_regex_match (r, response, 0, &match_info) &&
        mm_get_uint_from_match_info (match_info, 1, &aid))
        return (gint) aid;
    return -1;
}

/* Plain ERROR and +CME ERROR: 100 both end up as MM_MOBILE_EQUIPMENT_ERROR_UNKNOWN.
 * Numeric codes ModemManager does not know (e.g. 5745) do too, but then the
 * message carries the code. */
static gboolean
error_is_syntax (const GError *error)
{
    return (g_error_matches (error, MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_UNKNOWN) &&
            !strstr (error->message, "error: "));
}

/* The modem gives an error code of its own: "...: 5847" */
static gboolean
error_is_code (const GError *error,
               const gchar  *code)
{
    return (g_error_matches (error, MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_UNKNOWN) &&
            g_str_has_suffix (error->message, code));
}

/*****************************************************************************/
/* Other bearers */

typedef struct {
    MMBroadbandBearerMtkEccci *self;
    gint                       aid;   /* -1: any */
    gint                       netif; /* -1: any */
    const gchar               *apn;   /* NULL: any */
    MMBroadbandBearerMtkEccci *found; /* not a reference */
} BearerSearch;

static void
bearer_search_cb (MMBaseBearer *base,
                  BearerSearch *search)
{
    MMBroadbandBearerMtkEccci *bearer;
    gint                       eif_id;

    if (!MM_IS_BROADBAND_BEARER_MTK_ECCCI (base))
        return;
    bearer = MM_BROADBAND_BEARER_MTK_ECCCI (base);
    if (bearer == search->self)
        return;
    eif_id = bearer->priv->eif_id >= 0 ? bearer->priv->eif_id : bearer->priv->pending_eif_id;
    if ((search->aid >= 0 && bearer->priv->aid != search->aid) ||
        (search->netif >= 0 && (eif_id < 0 || eif_id % 100 != search->netif)) ||
        (search->apn && (!bearer->priv->apn || g_ascii_strcasecmp (bearer->priv->apn, search->apn) != 0)))
        return;
    search->found = bearer;
}

/* Another bearer of this SIM with that PDN id */
static MMBroadbandBearerMtkEccci *
bearer_with_aid (MMBroadbandBearerMtkEccci *self,
                 MMBroadbandModemMtkEccci  *modem,
                 gint                       aid)
{
    BearerSearch search = { self, aid, -1, NULL, NULL };

    if (aid >= 0)
        mm_broadband_modem_mtk_eccci_foreach_bearer (modem, (MMBearerListForeachFunc) bearer_search_cb, &search);
    return search.found;
}

/* Another bearer of either SIM on that net port */
static MMBroadbandBearerMtkEccci *
bearer_with_netif (MMBroadbandBearerMtkEccci *self,
                   gint                       netif)
{
    BearerSearch search = { self, -1, netif, NULL, NULL };

    if (netif >= 0)
        mm_broadband_modem_mtk_eccci_foreach_bearer (NULL, (MMBearerListForeachFunc) bearer_search_cb, &search);
    return search.found;
}

/* Another bearer of this SIM that sets up, has or releases a PDN of that APN */
static gboolean
apn_in_use (MMBroadbandBearerMtkEccci *self,
            MMBroadbandModemMtkEccci  *modem,
            const gchar               *apn)
{
    BearerSearch search = { self, -1, -1, apn, NULL };

    mm_broadband_modem_mtk_eccci_foreach_bearer (modem, (MMBearerListForeachFunc) bearer_search_cb, &search);
    return search.found && mm_base_bearer_get_status (MM_BASE_BEARER (search.found)) != MM_BEARER_STATUS_DISCONNECTED;
}

static void
pdn_verified_down (MMBroadbandBearerMtkEccci *self)
{
    self->priv->down_verified = TRUE;
    mm_base_bearer_report_connection_status (MM_BASE_BEARER (self), MM_BEARER_CONNECTION_STATUS_DISCONNECTED);
}

/*****************************************************************************/
/* Connection */

typedef enum {
    CONNECT_STEP_FIRST,
    CONNECT_STEP_APN_TABLE,
    CONNECT_STEP_EDALLOW,
    CONNECT_STEP_INHERITED,
    CONNECT_STEP_WAIT_ATTACH,
    CONNECT_STEP_ACTIVATE,
    CONNECT_STEP_AID,
    CONNECT_STEP_STRICT_DETAILS, /* strict: APN and addresses of the PDN before its interface */
    CONNECT_STEP_STRICT_CGPADDR,
    CONNECT_STEP_IFST,
    CONNECT_STEP_DATA_PORT,
    CONNECT_STEP_EIF_UP,
    CONNECT_STEP_EPDN_ADDR,
    CONNECT_STEP_CGPADDR,
    CONNECT_STEP_CGCONTRDP,
    CONNECT_STEP_LAST,
} ConnectStep;

typedef struct {
    MMBroadbandModemMtkEccci *modem;
    MMPortSerialAt           *primary;
    ConnectStep               step;

    /* request */
    MMBearerIpFamily          ip_family; /* IPV4, IPV6 or IPV4V6 */
    gchar                    *apn;
    gchar                    *user;
    gchar                    *password;
    guint                     authtype;
    const gchar              *protocol;
    guint                     pdn_class;
    gboolean                  ims;
    MMMtkEccciApnEntry       *entry;       /* in the APN table, NULL: the attach APN */
    GPtrArray                *table_cmds;  /* NULL: not started */

    /* progress */
    gchar                    *ims_operators; /* for the setting of the modem, NULL: not looked at yet */
    gint64                    edallow_deadline;
    GList                    *contexts;
    GList                    *pending;
    gint                      candidate;   /* not owned until identification completes */
    gint64                    recovery_deadline;
    guint                     apn_cmd;
    gboolean                  apn_table_ok;
    gboolean                  short_form;
    guint                     attach_waits; /* left for the current wait */
    gboolean                  retried;
    gboolean                  activated;
    gboolean                  identified;  /* strict: the PDN id is proven */
    gboolean                  details_retried;
    gboolean                  searched;    /* the active PDNs were looked through */
    gint                      hint;        /* strict: reported PDN with an unexpected APN, -1: none */
    gint                      aid;
    guint                     step_wait_id;
    guint                     aid_wait_tries;
    gboolean                  lookup_retried;
    guint                     in_progress_tries;
    guint                     eif_wait_tries;
    MMMtkEccciActivation     *activation;  /* NULL: not sent, or its interface is known */
    gboolean                  ask_addresses;
    gboolean                  all_addresses; /* strict: AT+CGPADDR asked, a family without address has none */
    gint                      trans_id;
    gint                      pdn_seq0;
    guint                     eif_type;
    guint                     mtu;
    MMPort                   *data;

    /* results */
    gchar                    *ipv4;
    guint                     ipv4_prefix;
    const gchar              *ipv4_source;
    gchar                    *ipv4_gateway;
    gchar                    *ipv6;
    const gchar              *ipv6_source;
    GPtrArray                *dns4;
    GPtrArray                *dns6;
    GPtrArray                *pcscf4;
    GPtrArray                *pcscf6;
    gint                      signalling;
    guint                     ebi; /* EPS bearer identity, 0: not reported */
} ConnectContext;

static void
connect_context_free (ConnectContext *ctx)
{
    if (ctx->step_wait_id)
        g_source_remove (ctx->step_wait_id);
    /* never left in the hands of a bearer that is gone */
    mm_broadband_modem_mtk_eccci_end_table_write (ctx->modem, ctx, ctx->ims, NULL, FALSE);
    g_clear_pointer (&ctx->activation, mm_broadband_modem_mtk_eccci_activation_free);
    g_clear_object (&ctx->modem);
    g_clear_object (&ctx->primary);
    g_clear_object (&ctx->data);
    mm_3gpp_pdp_context_active_list_free (ctx->contexts);
    g_free (ctx->apn);
    g_free (ctx->user);
    g_free (ctx->password);
    g_free (ctx->ims_operators);
    if (ctx->entry)
        mm_broadband_modem_mtk_eccci_apn_entry_free (ctx->entry);
    if (ctx->table_cmds)
        g_ptr_array_unref (ctx->table_cmds);
    g_free (ctx->ipv4);
    g_free (ctx->ipv4_gateway);
    g_free (ctx->ipv6);
    g_ptr_array_unref (ctx->dns4);
    g_ptr_array_unref (ctx->dns6);
    g_ptr_array_unref (ctx->pcscf4);
    g_ptr_array_unref (ctx->pcscf6);
    g_slice_free (ConnectContext, ctx);
}

static gboolean
want_ipv4 (ConnectContext *ctx)
{
    return !!(ctx->ip_family & (MM_BEARER_IP_FAMILY_IPV4 | MM_BEARER_IP_FAMILY_IPV4V6));
}

static gboolean
want_ipv6 (ConnectContext *ctx)
{
    return !!(ctx->ip_family & (MM_BEARER_IP_FAMILY_IPV6 | MM_BEARER_IP_FAMILY_IPV4V6));
}

/* Nothing left to ask for. IMS: the network decides on the IP family. */
static gboolean
has_addresses (ConnectContext *ctx)
{
    return (ctx->ims && (ctx->ipv4 || ctx->ipv6)) ||
           ((!want_ipv4 (ctx) || ctx->ipv4) && (!want_ipv6 (ctx) || ctx->ipv6));
}

/* see the beginning of this file */
static gboolean
strict (ConnectContext *ctx)
{
    return ctx->ims || mm_broadband_modem_mtk_eccci_get_ims_used ();
}

static void connect_step (GTask *task);
static MMModem3gppPacketServiceState packet_service_state (ConnectContext *ctx);

static void
connect_at (GTask               *task,
            const gchar         *command,
            guint                timeout,
            GAsyncReadyCallback  callback)
{
    ConnectContext *ctx = g_task_get_task_data (task);

    mm_base_modem_at_command_full (MM_BASE_MODEM (ctx->modem),
                                   MM_IFACE_PORT_AT (ctx->primary),
                                   command,
                                   timeout,
                                   FALSE, /* allow_cached */
                                   FALSE, /* is_raw */
                                   NULL,
                                   callback,
                                   task);
}

static void
connect_next (GTask *task)
{
    ConnectContext *ctx = g_task_get_task_data (task);

    ctx->step++;
    connect_step (task);
}

/*
 * The interface state of a PDN is confirmed to the modem:
 * AT+EIF=<id>,"ifst","up",<type> after the "+EIF: <id>, ifup" report and
 * AT+EIF=<id>,"ifst","down",0 after the deactivation. Without the "down" the
 * modem keeps the interface id in use. <id> is the full id, not id % 100.
 */
/* dual SIM: the network command channel at the data SIM's modem object, else the given port */
static MMPortSerialAt *
eif_port (MMBaseModem    *modem,
          MMPortSerialAt *port)
{
    MMPortSerialAt *nw = NULL;

    if (MM_IS_BROADBAND_MODEM_MTK_ECCCI (modem))
        nw = mm_broadband_modem_mtk_eccci_peek_nw_cmd_port (MM_BROADBAND_MODEM_MTK_ECCCI (modem));
    return nw ? nw : port;
}

static void
eif_down (MMBaseModem    *modem,
          MMPortSerialAt *port,
          gint            eif_id)
{
    g_autofree gchar *cmd = NULL;

    port = eif_port (modem, port);
    if (eif_id < 0 || !port)
        return;
    cmd = g_strdup_printf ("+EIF=%d,\"ifst\",\"down\",0", eif_id);
    mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (port), cmd, 5,
                                   FALSE, FALSE, NULL, NULL, NULL);
}

MMImsNetdevMtkEccci *
mm_broadband_bearer_mtk_eccci_peek_ims_netdev (MMBroadbandBearerMtkEccci *self)
{
    return self->priv->netdev;
}

gint
mm_broadband_bearer_mtk_eccci_get_pdn (MMBroadbandBearerMtkEccci *self,
                                       guint                     *ebi)
{
    *ebi = self->priv->aid >= 0 ? self->priv->ebi : 0;
    return self->priv->aid;
}

static void
clear_netdev (MMImsNetdevMtkEccci **netdev)
{
    g_clear_pointer (netdev, mm_ims_netdev_mtk_eccci_free);
}

/* Before a PDN for IMS comes up on one of them: all net devices that no bearer uses */
static gboolean
secure_net_ports (MMBroadbandBearerMtkEccci  *self,
                  ConnectContext             *ctx,
                  GError                    **error)
{
    g_autoptr(GPtrArray) candidates = g_ptr_array_new_with_free_func ((GDestroyNotify) mm_ims_netdev_mtk_eccci_free);
    guint                i;

    for (i = 0; i < NET_PORTS; i++) {
        g_autofree gchar    *name = g_strdup_printf ("ccmni%u", i);
        MMPort              *port = mm_broadband_modem_mtk_eccci_peek_net_port (ctx->modem, name);
        MMImsNetdevMtkEccci *netdev;
        GError              *inner_error = NULL;

        if (!port || mm_port_get_connected (port) || bearer_with_netif (self, (gint) i))
            continue;
        netdev = mm_ims_netdev_mtk_eccci_new (name, &inner_error);
        if (netdev)
            g_ptr_array_add (candidates, netdev);
        else if (g_error_matches (inner_error, MM_CORE_ERROR, MM_CORE_ERROR_NOT_FOUND))
            /* without a device there is nothing that could get a route */
            g_error_free (inner_error);
        else {
            g_propagate_error (error, inner_error);
            return FALSE;
        }
    }
    /* only now the ones of an attempt before */
    g_clear_pointer (&self->priv->candidates, g_ptr_array_unref);
    self->priv->candidates = g_steal_pointer (&candidates);
    return TRUE;
}

typedef struct {
    MMBaseModem          *modem;
    gint                  eif_id;
    MMImsNetdevMtkEccci  *netdev;
    GPtrArray            *candidates;
    MMMtkEccciActivation *activation;
} FailedPdn;

static void
failed_pdn_ready (MMBaseModem  *modem,
                  GAsyncResult *res,
                  FailedPdn    *pdn)
{
    mm_base_modem_at_command_full_finish (modem, res, NULL);
    clear_netdev (&pdn->netdev);
    g_clear_pointer (&pdn->candidates, g_ptr_array_unref);
    g_clear_pointer (&pdn->activation, mm_broadband_modem_mtk_eccci_activation_free);
    eif_down (modem, mm_base_modem_peek_port_primary (modem), pdn->eif_id);
    g_object_unref (pdn->modem);
    g_free (pdn);
}

/* Deactivate a PDN of a failed attempt, without waiting for the answer */
static void
connect_deactivate (GTask *task)
{
    MMBroadbandBearerMtkEccci *self = g_task_get_source_object (task);
    ConnectContext            *ctx = g_task_get_task_data (task);
    g_autofree gchar          *cmd = NULL;

    if (!ctx->activated)
        return;
    if (self->priv->pending_down) {
        /* gone already, another PDN may have the id by now */
        clear_netdev (&self->priv->netdev);
        eif_down (MM_BASE_MODEM (ctx->modem), ctx->primary, ctx->trans_id);
        return;
    }
    if (ctx->aid < 0 || (strict (ctx) && !ctx->identified)) {
        /* the AT side keeps using the APN: the next activation is refused
         * as in use (+CME ERROR: 5847), which then releases it */
        mm_obj_warn (self, "PDN was activated but its id is unknown: released at the next attempt");
        mm_broadband_modem_mtk_eccci_set_pdn_inherited (ctx->modem, ctx->ims, TRUE);
        return;
    }
    cmd = g_strdup_printf ("+EAPNACT=0,%d,1", ctx->aid);
    if (self->priv->netdev || self->priv->candidates) {
        FailedPdn *pdn = g_new0 (FailedPdn, 1);

        pdn->modem = g_object_ref (MM_BASE_MODEM (ctx->modem));
        pdn->eif_id = ctx->trans_id;
        pdn->netdev = g_steal_pointer (&self->priv->netdev);
        pdn->candidates = g_steal_pointer (&self->priv->candidates);
        /* until then another bearer cannot be sure about its interface */
        pdn->activation = g_steal_pointer (&ctx->activation);
        mm_base_modem_at_command_full (MM_BASE_MODEM (ctx->modem), MM_IFACE_PORT_AT (ctx->primary),
                                       cmd, DEACT_TIMEOUT, FALSE, FALSE, NULL,
                                       (GAsyncReadyCallback) failed_pdn_ready, pdn);
        return;
    }
    mm_base_modem_at_command_full (MM_BASE_MODEM (ctx->modem), MM_IFACE_PORT_AT (ctx->primary),
                                   cmd, DEACT_TIMEOUT, FALSE, FALSE, NULL, NULL, NULL);
    eif_down (MM_BASE_MODEM (ctx->modem), ctx->primary, ctx->trans_id);
}

static void
connect_fail (GTask  *task,
              GError *error)
{
    MMBroadbandBearerMtkEccci *self = g_task_get_source_object (task);
    ConnectContext            *ctx = g_task_get_task_data (task);

    connect_deactivate (task);
    clear_netdev (&self->priv->netdev);
    /* a PDN that is still there and not identified is on one of them, until the next attempt */
    if (!ctx->activated || ctx->identified)
        g_clear_pointer (&self->priv->candidates, g_ptr_array_unref);
    /* a late "ifdown" is about this bearer */
    if (strict (ctx) && ctx->trans_id >= 0)
        self->priv->released_eif_id = ctx->trans_id;
    self->priv->pending_eif_id = -1;
    self->priv->pending_down = FALSE;
    g_clear_pointer (&self->priv->apn, g_free);
    g_task_return_error (task, error);
    g_object_unref (task);
}

static void
take_address (MMBroadbandBearerMtkEccci *self,
              ConnectContext            *ctx,
              const gchar               *field,
              const gchar               *source)
{
    g_autofree gchar *v4 = NULL;
    g_autofree gchar *v6 = NULL;
    guint             prefix = 0;

    if (!mm_mtk_eccci_parse_address (field, &v4, &prefix, &v6))
        return;
    if (v4 && !ctx->ipv4) {
        ctx->ipv4 = g_steal_pointer (&v4);
        ctx->ipv4_prefix = prefix;
        ctx->ipv4_source = source;
        mm_obj_dbg (self, "IPv4 address from %s: %s%s", source,
                    mm_log_str_personal_info (ctx->ipv4), prefix ? " (with mask)" : "");
    }
    if (v6 && !ctx->ipv6) {
        ctx->ipv6 = g_steal_pointer (&v6);
        ctx->ipv6_source = source;
        mm_obj_dbg (self, "IPv6 address from %s: %s", source, mm_log_str_personal_info (ctx->ipv6));
    }
}

/* the addresses of src not yet in dest */
static void
add_addresses (GPtrArray *dest,
               GPtrArray *src)
{
    guint i;

    for (i = 0; i < src->len; i++)
        if (!g_ptr_array_find_with_equal_func (dest, g_ptr_array_index (src, i), g_str_equal, NULL))
            g_ptr_array_add (dest, g_strdup (g_ptr_array_index (src, i)));
}

/* --- result ------------------------------------------------------------- */

/* The P-CSCF addresses as additional items of an IP configuration */
static GVariant *
ip_config_with_pcscf (GVariant  *config,
                      GPtrArray *addresses)
{
    GVariantDict dict;
    guint        i;

    g_variant_dict_init (&dict, config);
    for (i = 0; i < addresses->len; i++) {
        g_autofree gchar *key = g_strdup_printf ("pcscf%u", i + 1);

        g_variant_dict_insert (&dict, key, "s", g_ptr_array_index (addresses, i));
    }
    return g_variant_dict_end (&dict);
}

/* The interface went down after the last step, before the bearer was connected */
static gboolean
down_while_connecting_cb (MMBroadbandBearerMtkEccci *self)
{
    if (mm_base_bearer_get_status (MM_BASE_BEARER (self)) == MM_BEARER_STATUS_CONNECTED)
        pdn_verified_down (self);
    return G_SOURCE_REMOVE;
}

/* MMBearerIpConfig has no P-CSCF. The base class has set the properties right
 * before the status, and D-Bus signals go out from the main loop later: the
 * clients see one change with everything. */
static void
status_changed (MMBroadbandBearerMtkEccci *self)
{
    if (mm_base_bearer_get_status (MM_BASE_BEARER (self)) != MM_BEARER_STATUS_CONNECTED)
        return;
    if (self->priv->pending_down) {
        self->priv->pending_down = FALSE;
        g_idle_add_full (G_PRIORITY_HIGH, (GSourceFunc) down_while_connecting_cb, g_object_ref (self), g_object_unref);
    }
    if (self->priv->pcscf4 && self->priv->pcscf4->len)
        mm_gdbus_bearer_set_ip4_config (MM_GDBUS_BEARER (self),
                                        ip_config_with_pcscf (mm_gdbus_bearer_get_ip4_config (MM_GDBUS_BEARER (self)),
                                                              self->priv->pcscf4));
    if (self->priv->pcscf6 && self->priv->pcscf6->len)
        mm_gdbus_bearer_set_ip6_config (MM_GDBUS_BEARER (self),
                                        ip_config_with_pcscf (mm_gdbus_bearer_get_ip6_config (MM_GDBUS_BEARER (self)),
                                                              self->priv->pcscf6));
}

static void
connect_finish_success (GTask *task)
{
    MMBroadbandBearerMtkEccci   *self = g_task_get_source_object (task);
    ConnectContext              *ctx = g_task_get_task_data (task);
    g_autoptr(MMBearerIpConfig)  ipv4 = NULL;
    g_autoptr(MMBearerIpConfig)  ipv6 = NULL;
    MMBearerConnectResult       *result;
    guint                        mtu;

    mtu = (ctx->mtu >= 1280 && ctx->mtu <= 1500) ? ctx->mtu : DEFAULT_MTU;
    g_ptr_array_add (ctx->dns4, NULL);
    g_ptr_array_add (ctx->dns6, NULL);

    if (want_ipv4 (ctx) && ctx->ipv4) {
        guint prefix = ctx->ipv4_prefix ? ctx->ipv4_prefix : 32;

        ipv4 = mm_bearer_ip_config_new ();
        mm_bearer_ip_config_set_method (ipv4, MM_BEARER_IP_METHOD_STATIC);
        mm_bearer_ip_config_set_address (ipv4, ctx->ipv4);
        mm_bearer_ip_config_set_prefix (ipv4, prefix);
        /* no gateway on a /32 RAWIP link: the default route goes over the device */
        if (ctx->ipv4_gateway && prefix < 32)
            mm_bearer_ip_config_set_gateway (ipv4, ctx->ipv4_gateway);
        if (ctx->dns4->len > 1)
            mm_bearer_ip_config_set_dns (ipv4, (const gchar **) ctx->dns4->pdata);
        mm_bearer_ip_config_set_mtu (ipv4, mtu);
    }

    if (want_ipv6 (ctx) && ctx->ipv6) {
        g_autofree gchar *ll = NULL;

        ll = ipv6_link_local_from (ctx->ipv6);
        if (!ll)
            mm_obj_warn (self, "IPv6 address without interface identifier: IPv6 not configured");
        else {
            /* "DHCP" means automatic here: SLAAC with the interface
             * identifier of the link-local address */
            ipv6 = mm_bearer_ip_config_new ();
            mm_bearer_ip_config_set_method (ipv6, MM_BEARER_IP_METHOD_DHCP);
            mm_bearer_ip_config_set_address (ipv6, ll);
            mm_bearer_ip_config_set_prefix (ipv6, 64);
            if (ctx->dns6->len > 1)
                mm_bearer_ip_config_set_dns (ipv6, (const gchar **) ctx->dns6->pdata);
            mm_bearer_ip_config_set_mtu (ipv6, mtu);
        }
    }

    if (!ipv4 && !ipv6) {
        connect_fail (task, g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                         "PDN %d is active, but the modem reported no address of the requested family",
                                         ctx->aid));
        return;
    }

    mm_obj_info (self, "PDN %d up on %s: IPv4 %s, IPv6 %s, %u DNS server(s), MTU %u",
                 ctx->aid, mm_port_get_device (ctx->data),
                 ipv4 ? ctx->ipv4_source : "none",
                 ipv6 ? ctx->ipv6_source : "none",
                 (ipv4 ? ctx->dns4->len - 1 : 0) + (ipv6 ? ctx->dns6->len - 1 : 0),
                 mtu);

    self->priv->aid = ctx->aid;
    self->priv->ebi = ctx->ebi;
    self->priv->eif_id = ctx->trans_id;
    self->priv->pending_eif_id = -1;
    self->priv->down_verified = FALSE;
    self->priv->generation++;
    g_clear_pointer (&self->priv->pcscf4, g_ptr_array_unref);
    g_clear_pointer (&self->priv->pcscf6, g_ptr_array_unref);
    if (ctx->ims) {
        guint n = (ipv4 ? ctx->pcscf4->len : 0) + (ipv6 ? ctx->pcscf6->len : 0);

        if (ipv4)
            self->priv->pcscf4 = g_ptr_array_ref (ctx->pcscf4);
        if (ipv6)
            self->priv->pcscf6 = g_ptr_array_ref (ctx->pcscf6);
        if (n)
            mm_obj_info (self, "PDN %d for IMS: %u P-CSCF, signalling flag %d", ctx->aid, n, ctx->signalling);
        else
            mm_obj_warn (self, "PDN %d for IMS: the network gave no P-CSCF address", ctx->aid);
    }
    result = mm_bearer_connect_result_new (ctx->data, ipv4, ipv6);
    /* the generic +CGEV PDN DEACT handling matches bearers by profile id */
    mm_bearer_connect_result_set_profile_id (result, ctx->aid);
    g_task_return_pointer (task, result, (GDestroyNotify) mm_bearer_connect_result_unref);
    g_object_unref (task);
}

/* --- 5. addresses and DNS ---------------------------------------------- */

static void
take_details (MMBroadbandBearerMtkEccci *self,
              ConnectContext            *ctx,
              MMMtkEccciPdnDetails      *details)
{
    if (details->ipv4 && !ctx->ipv4) {
        ctx->ipv4 = g_strdup (details->ipv4);
        ctx->ipv4_prefix = details->ipv4_prefix;
        ctx->ipv4_source = "+CGCONTRDP";
    }
    if (details->ipv6 && !ctx->ipv6) {
        ctx->ipv6 = g_strdup (details->ipv6);
        ctx->ipv6_source = "+CGCONTRDP";
    }
    if (!ctx->ipv4_gateway)
        ctx->ipv4_gateway = g_strdup (details->ipv4_gateway);
    add_addresses (ctx->dns4, details->dns4);
    add_addresses (ctx->dns6, details->dns6);
    add_addresses (ctx->pcscf4, details->pcscf4);
    add_addresses (ctx->pcscf6, details->pcscf6);
    if (details->signalling >= 0)
        ctx->signalling = details->signalling;
    if (details->ebi)
        ctx->ebi = details->ebi;
}

static void
cgcontrdp_ready (MMBaseModem  *modem,
                 GAsyncResult *res,
                 GTask        *task)
{
    MMBroadbandBearerMtkEccci *self = g_task_get_source_object (task);
    ConnectContext            *ctx = g_task_get_task_data (task);
    g_autoptr(GError)          error = NULL;
    g_autoptr(MMMtkEccciPdnDetails) details = NULL;
    const gchar               *response;

    response = mm_base_modem_at_command_full_finish (modem, res, &error);
    if (!response) {
        mm_obj_warn (self, "couldn't read PDN %d details: %s", ctx->aid, error->message);
        connect_next (task);
        return;
    }

    details = mm_mtk_eccci_pdn_details_new (response, (guint) ctx->aid);
    g_free (self->priv->pdn_apn);
    self->priv->pdn_apn = details->apn_differs ? NULL : g_strdup (details->apn);
    take_details (self, ctx, details);
    mm_obj_dbg (self, "PDN %d: %u IPv4 and %u IPv6 DNS server(s) from +CGCONTRDP",
                ctx->aid, ctx->dns4->len, ctx->dns6->len);
    connect_next (task);
}

static void
cgpaddr_ready (MMBaseModem  *modem,
               GAsyncResult *res,
               GTask        *task)
{
    MMBroadbandBearerMtkEccci *self = g_task_get_source_object (task);
    ConnectContext            *ctx = g_task_get_task_data (task);
    g_autoptr(GError)          error = NULL;
    g_auto(GStrv)              lines = NULL;
    const gchar               *response;
    guint                      i, f;

    response = mm_base_modem_at_command_full_finish (modem, res, &error);
    if (!response) {
        mm_obj_dbg (self, "AT+CGPADDR=%d failed: %s", ctx->aid, error->message);
        connect_next (task);
        return;
    }
    lines = g_strsplit_set (response, "\r\n", -1);
    for (i = 0; lines[i]; i++) {
        g_auto(GStrv) fields = NULL;

        if (!g_str_has_prefix (lines[i], "+CGPADDR:"))
            continue;
        fields = mm_mtk_eccci_split_fields (lines[i], "+CGPADDR:");
        if (!cid_matches (fields[0], ctx->aid))
            continue;
        for (f = 1; fields[f]; f++)
            take_address (self, ctx, fields[f], "+CGPADDR");
    }
    connect_next (task);
}

static void
epdn_addr_ready (MMBaseModem  *modem,
                 GAsyncResult *res,
                 GTask        *task)
{
    MMBroadbandBearerMtkEccci *self = g_task_get_source_object (task);
    ConnectContext            *ctx = g_task_get_task_data (task);
    g_autoptr(GError)          error = NULL;
    g_auto(GStrv)              lines = NULL;
    const gchar               *response;
    guint                      i;

    response = mm_base_modem_at_command_full_finish (modem, res, &error);
    if (!response) {
        mm_obj_dbg (self, "AT+EPDN=%d,\"addr\" failed: %s", ctx->aid, error->message);
        connect_next (task);
        return;
    }
    /* +EPDN: <aid>,"addr",<type>,<address> */
    lines = g_strsplit_set (response, "\r\n", -1);
    for (i = 0; lines[i]; i++) {
        g_auto(GStrv) fields = NULL;

        if (!g_str_has_prefix (lines[i], "+EPDN:"))
            continue;
        fields = mm_mtk_eccci_split_fields (lines[i], "+EPDN:");
        if (g_strv_length (fields) < 4 || !cid_matches (fields[0], ctx->aid) ||
            !g_str_equal (fields[1], "addr"))
            continue;
        take_address (self, ctx, fields[3], "+EPDN addr");
    }
    connect_next (task);
}

/* --- strict: APN and addresses before the interface ---------------------- */

static void cgact_query_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task);
static gboolean retry_step_cb (GTask *task);

/* The PDN of this bearer is known. Another bearer that still claims the id
 * had it before and missed the end of its PDN. */
static void
pdn_identified (GTask *task)
{
    MMBroadbandBearerMtkEccci *self = g_task_get_source_object (task);
    ConnectContext            *ctx = g_task_get_task_data (task);
    MMBroadbandBearerMtkEccci *other;

    ctx->identified = TRUE;
    other = bearer_with_aid (self, ctx->modem, ctx->aid);
    if (other) {
        mm_obj_msg (self, "PDN id %d was given to this bearer, the PDN of %s with that id is gone",
                    ctx->aid, mm_base_bearer_get_path (MM_BASE_BEARER (other)));
        pdn_verified_down (other);
    }
}

/* The network can give the internet PDN another APN than the requested one.
 * Taken for it when no PDN has the requested one, and never the one for IMS. */
static gboolean
may_be_renamed (ConnectContext *ctx,
                const gchar    *reported)
{
    const gchar *ims = mm_broadband_modem_mtk_eccci_get_table_apn (ctx->modem, TRUE);

    return !ims || !mm_mtk_eccci_apn_matches (ims, reported);
}

static void
strict_details_ready (MMBaseModem  *modem,
                      GAsyncResult *res,
                      GTask        *task)
{
    MMBroadbandBearerMtkEccci      *self = g_task_get_source_object (task);
    ConnectContext                 *ctx = g_task_get_task_data (task);
    g_autoptr(GError)               error = NULL;
    g_autoptr(MMMtkEccciPdnDetails) details = NULL;
    const gchar                    *response;

    response = mm_base_modem_at_command_full_finish (modem, res, &error);
    if (response)
        details = mm_mtk_eccci_pdn_details_new (response, (guint) ctx->aid);
    if (!details || (!details->apn && !details->apn_differs)) {
        /* may be too early */
        if (!ctx->details_retried) {
            ctx->details_retried = TRUE;
            ctx->step_wait_id = g_timeout_add_seconds (1, (GSourceFunc) retry_step_cb, task);
            return;
        }
        connect_fail (task, g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_RETRY,
                                         "couldn't tell whose PDN %d is: %s", ctx->aid,
                                         error ? error->message : "no APN reported"));
        return;
    }
    if (details->apn_differs ||
        (!mm_mtk_eccci_apn_matches (ctx->apn, details->apn) && ctx->hint != ctx->aid)) {
        if (ctx->searched) {
            connect_fail (task, g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_RETRY,
                                             "PDN %d has another APN", ctx->aid));
            return;
        }
        mm_obj_dbg (self, "PDN %d has another APN: looking for the one of this bearer", ctx->aid);
        if (!ctx->ims && !details->apn_differs && may_be_renamed (ctx, details->apn))
            ctx->hint = ctx->aid;
        ctx->aid = -1;
        connect_at (task, "+CGACT?", 5, (GAsyncReadyCallback) cgact_query_ready);
        return;
    }
    g_free (self->priv->pdn_apn);
    self->priv->pdn_apn = g_strdup (details->apn);
    pdn_identified (task);
    take_details (self, ctx, details);
    connect_next (task);
}

/* --- 4. interface ------------------------------------------------------- */

/*
 * The modem also reports the ccmni index to the kernel driver (queue
 * mapping RPC). When there is no AT indication, the driver keeps
 * the last one in /sys/module/eccci/parameters/pdn_netif and counts the
 * reports in pdn_seq. -1 when the file is missing (older driver).
 */
#define ECCCI_PARAMS "/sys/module/eccci/parameters/"

static gint
read_eccci_param (const gchar *name)
{
    g_autofree gchar *path = NULL;
    g_autofree gchar *contents = NULL;
    guint             val;

    path = g_strconcat (ECCCI_PARAMS, name, NULL);
    if (!g_file_get_contents (path, &contents, NULL, NULL) ||
        !mm_get_uint_from_str (g_strstrip (contents), &val) || val > G_MAXINT)
        return -1;
    return (gint) val;
}

static gboolean
select_data_port (MMBroadbandBearerMtkEccci *self,
                  ConnectContext            *ctx)
{
    g_autofree gchar *name = NULL;
    MMPort           *port;
    gint              netif;

    /* The low two decimal digits identify the interface. The driver's
     * last report is global, so only use a fresh one without an AT id.
     * A CID is not an interface index. */
    if (ctx->trans_id >= 0)
        netif = ctx->trans_id % 100;
    else if (ctx->ims)
        return FALSE;
    else {
        gint seq = read_eccci_param ("pdn_seq");

        if (ctx->pdn_seq0 < 0 || seq < 0 || seq - ctx->pdn_seq0 != 1)
            return FALSE;
        netif = read_eccci_param ("pdn_netif");
        if (netif < 0 || read_eccci_param ("pdn_seq") != seq)
            return FALSE;
        mm_obj_dbg (self, "driver reports the new PDN on ccmni%d", netif);
        /* the report is not left over for the next PDN */
        if (strict (ctx) && !bearer_with_netif (self, netif))
            mm_broadband_modem_mtk_eccci_eif_take_netif (netif, &ctx->trans_id, &ctx->eif_type, &ctx->mtu);
    }
    name = g_strdup_printf ("ccmni%d", netif);
    if (strict (ctx) && bearer_with_netif (self, netif)) {
        mm_obj_warn (self, "%s is in use by another bearer", name);
        return FALSE;
    }
    port = mm_broadband_modem_mtk_eccci_peek_net_port (ctx->modem, name);
    if (!port)
        return FALSE;
    ctx->data = g_object_ref (port);
    return TRUE;
}

static void
eif_up_ready (MMBaseModem  *modem,
              GAsyncResult *res,
              GTask        *task)
{
    MMBroadbandBearerMtkEccci *self = g_task_get_source_object (task);
    g_autoptr(GError)          error = NULL;

    /* data flowed without it on this modem: a refusal is only logged */
    if (!mm_base_modem_at_command_full_finish (modem, res, &error))
        mm_obj_warn (self, "AT+EIF ifst up refused: %s", error->message);
    else
        mm_obj_dbg (self, "interface up confirmed to the modem");
    connect_next (task);
}

/* "update" omits both RAT and MTU. Addresses follow the family field. */
static gboolean
parse_epdn_interface (ConnectContext *ctx,
                      GStrv           fields)
{
    guint n = g_strv_length (fields);
    guint id, type, mtu = 0;

    if (n < 4 || !cid_matches (fields[0], ctx->aid))
        return FALSE;
    if (g_str_equal (fields[1], "new")) {
        if (n < 6 || !mm_get_uint_from_str (fields[3], &id) ||
            !mm_get_uint_from_str (fields[4], &mtu) ||
            !mm_get_uint_from_str (fields[5], &type))
            return FALSE;
    } else if (g_str_equal (fields[1], "update")) {
        if (!mm_get_uint_from_str (fields[2], &id) ||
            !mm_get_uint_from_str (fields[3], &type))
            return FALSE;
    } else
        return FALSE;
    if (id > G_MAXINT || type > 3)
        return FALSE;
    ctx->trans_id = (gint) id;
    ctx->eif_type = type;
    if (mtu)
        ctx->mtu = mtu;
    return TRUE;
}

static void
ifst_ready (MMBaseModem  *modem,
            GAsyncResult *res,
            GTask        *task)
{
    MMBroadbandBearerMtkEccci *self = g_task_get_source_object (task);
    ConnectContext            *ctx = g_task_get_task_data (task);
    g_autoptr(GError)          error = NULL;
    g_auto(GStrv)              lines = NULL;
    const gchar               *response;
    gboolean                   seen = FALSE;
    guint                      i;

    response = mm_base_modem_at_command_full_finish (modem, res, &error);
    if (!response) {
        mm_obj_warn (self, "AT+EPDN=%d,\"ifst\" failed: %s", ctx->aid, error->message);
        connect_next (task);
        return;
    }
    lines = g_strsplit_set (response, "\r\n", -1);
    for (i = 0; lines[i] && !seen; i++) {
        g_auto(GStrv) fields = NULL;

        if (!g_str_has_prefix (lines[i], "+EPDN:"))
            continue;
        fields = mm_mtk_eccci_split_fields (lines[i], "+EPDN:");
        seen = parse_epdn_interface (ctx, fields);
        if (!seen && g_strv_length (fields) >= 3 && cid_matches (fields[0], ctx->aid) &&
            g_str_equal (fields[1], "err"))
            mm_obj_warn (self, "AT+EPDN ifst: error %s", fields[2]);
    }
    if (!seen)
        mm_obj_dbg (self, "AT+EPDN=%d,\"ifst\": no matching interface in the reply", ctx->aid);
    connect_next (task);
}

/* --- 3. activation ------------------------------------------------------ */

/* Unknown numeric CME codes are carried in the message by ModemManager.
 * A busy PDN alone says nothing about who owns it. */
static gboolean
may_recover_pdn (ConnectContext *ctx,
                 const GError   *error)
{
    return (mm_broadband_modem_mtk_eccci_get_pdn_inherited (ctx->modem, ctx->ims) &&
            error_is_code (error, ": 5847"));
}

static gboolean
aid_wait_cb (GTask *task)
{
    MMBroadbandBearerMtkEccci *self = g_task_get_source_object (task);
    ConnectContext            *ctx = g_task_get_task_data (task);

    ctx->step_wait_id = 0;
    ctx->aid_wait_tries++;
    ctx->aid = mm_broadband_modem_mtk_eccci_pdn_act_take (ctx->modem);
    if (ctx->aid >= 0)
        mm_obj_dbg (self, "PDN id %d from +CGEV after the OK", ctx->aid);
    connect_step (task);
    return G_SOURCE_REMOVE;
}

static gboolean
retry_step_cb (GTask *task)
{
    ConnectContext *ctx = g_task_get_task_data (task);

    ctx->step_wait_id = 0;
    connect_step (task); /* same step: takes the report or waits once more */
    return G_SOURCE_REMOVE;
}

static void
ceer_ready (MMBaseModem  *modem,
            GAsyncResult *res,
            gpointer      unused)
{
    const gchar *response;

    response = mm_base_modem_at_command_full_finish (modem, res, NULL);
    if (response)
        mm_obj_info (modem, "activation failure cause: %s", response);
}

/*
 * In the reply to AT+EAPNACT=1 the modem names the interface of the PDN:
 *   +EIF: <id>, ifup, <type>, <ipv4>, <ipv6>
 *   +EIF: <id>, mtu, <mtu>
 * The PDN is on ccmni<id % 100> (id 101, 201, ... grows with every
 * activation); <type> 1 IPv4, 2 IPv6, 3 both.
 */
static void
parse_eif (const gchar *response,
           gint        *id,
           guint       *type,
           guint       *mtu)
{
    g_auto(GStrv) lines = NULL;
    guint         i;

    lines = g_strsplit (response, "\n", -1);
    for (i = 0; lines[i]; i++) {
        g_auto(GStrv) f = NULL;
        const gchar  *l = g_strstrip (lines[i]);
        guint         interface_id, value;

        if (!g_str_has_prefix (l, "+EIF:"))
            continue;
        f = mm_mtk_eccci_split_fields (l, "+EIF:");
        if (g_strv_length (f) < 3 || !mm_get_uint_from_str (f[0], &interface_id) ||
            interface_id > G_MAXINT || !mm_get_uint_from_str (f[2], &value))
            continue;
        if (g_str_equal (f[1], "ifup") && *id < 0) {
            *id = (gint) interface_id;
            *type = value;
        } else if (g_str_equal (f[1], "mtu") && *id == (gint) interface_id)
            *mtu = value;
    }
}

static void
activate_ready (MMBaseModem  *modem,
                GAsyncResult *res,
                GTask        *task)
{
    MMBroadbandBearerMtkEccci *self = g_task_get_source_object (task);
    ConnectContext            *ctx = g_task_get_task_data (task);
    GError                    *error = NULL;
    const gchar               *response;

    mm_broadband_modem_mtk_eccci_activation_answered (ctx->activation);
    response = mm_base_modem_at_command_full_finish (modem, res, &error);
    if (!response) {
        if (!ctx->short_form && error_is_syntax (error)) {
            mm_obj_info (self, "AT+EAPNACT with traffic descriptor refused (%s), using the short form",
                         error->message);
            g_error_free (error);
            ctx->short_form = TRUE;
            connect_step (task); /* same step again */
            return;
        }
        /* the modem is still busy with this PDN (+CME ERROR: 5843, for
         * about a second after a release right after a call), or it has not
         * applied the switch for IMS yet (5873; also without support of the
         * network for voice over IMS, then it stays so): same command again
         * shortly */
        if (g_error_matches (error, MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_UNKNOWN) &&
            (g_str_has_suffix (error->message, ": 5843") ||
             (ctx->ims && g_str_has_suffix (error->message, ": 5873"))) &&
            ctx->in_progress_tries < IN_PROGRESS_TRIES &&
            !g_cancellable_is_cancelled (g_task_get_cancellable (task))) {
            ctx->in_progress_tries++;
            mm_obj_dbg (self, "modem not ready for this PDN (%s): activating again", error->message);
            g_error_free (error);
            ctx->step_wait_id = g_timeout_add (IN_PROGRESS_WAIT_MS, (GSourceFunc) retry_step_cb, task);
            return;
        }
        /* refused while not attached for packet service (seen as +CME
         * ERROR: 5843 after calls that fell back to 2G): once more after
         * the attach */
        if (!ctx->retried &&
            (error->domain == MM_MOBILE_EQUIPMENT_ERROR || error->domain == MM_CONNECTION_ERROR) &&
            packet_service_state (ctx) != MM_MODEM_3GPP_PACKET_SERVICE_STATE_ATTACHED) {
            mm_obj_info (self, "PDN activation refused while not attached (%s): retrying after the attach",
                         error->message);
            g_error_free (error);
            ctx->retried = TRUE;
            ctx->attach_waits = ATTACH_WAITS_RETRY;
            ctx->step = CONNECT_STEP_WAIT_ATTACH;
            connect_step (task);
            return;
        }
        if (may_recover_pdn (ctx, error)) {
            mm_obj_info (self, "PDN in use after restart, checking the active contexts");
            g_error_free (error);
            connect_at (task, "+CGACT?", 5, (GAsyncReadyCallback) cgact_query_ready);
            return;
        }
        /* no answer from the modem: the PDN may come up all the same */
        if (ctx->ims && error->domain != MM_MOBILE_EQUIPMENT_ERROR && error->domain != MM_CONNECTION_ERROR)
            mm_broadband_modem_mtk_eccci_set_pdn_inherited (ctx->modem, TRUE, TRUE);
        mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (ctx->primary), "+CEER", 5,
                                       FALSE, FALSE, NULL, (GAsyncReadyCallback) ceer_ready, NULL);
        g_prefix_error (&error, "PDN activation failed: ");
        connect_fail (task, error);
        return;
    }

    mm_broadband_modem_mtk_eccci_set_pdn_inherited (ctx->modem, ctx->ims, FALSE);
    ctx->activated = TRUE;
    ctx->aid = mm_broadband_modem_mtk_eccci_pdn_act_take (ctx->modem);
    if (ctx->aid >= 0)
        mm_obj_dbg (self, "PDN id %d from +CGEV (URC handler)", ctx->aid);
    else if ((ctx->aid = parse_pdn_act (response)) >= 0)
        mm_obj_dbg (self, "PDN id %d from +CGEV (response text)", ctx->aid);
    if (strict (ctx)) {
        /* the id is only a hint yet, and the interface follows from the addresses */
        connect_next (task);
        return;
    }
    parse_eif (response, &ctx->trans_id, &ctx->eif_type, &ctx->mtu);
    /* the URC handler of the modem usually takes the lines out of the reply;
     * it also keeps a report from before the command (reused attach PDN) */
    if (ctx->trans_id < 0 &&
        mm_broadband_modem_mtk_eccci_eif_take (ctx->modem, &ctx->trans_id, &ctx->eif_type, &ctx->mtu)) {
        if (mm_broadband_modem_mtk_eccci_has_nw_urc_port (ctx->modem))
            mm_obj_msg (self, "+EIF: interface id %d from the network channel", ctx->trans_id);
        else
            mm_obj_dbg (self, "+EIF report from the URC handler");
    }
    if (ctx->trans_id >= 0)
        mm_obj_dbg (self, "+EIF: interface id %d, type %u, MTU %u", ctx->trans_id, ctx->eif_type, ctx->mtu);
    connect_next (task);
}

/* --- 1./2. APN table and data permission -------------------------------- */

static void
apn_table_ready (MMBaseModem  *modem,
                 GAsyncResult *res,
                 GTask        *task)
{
    MMBroadbandBearerMtkEccci *self = g_task_get_source_object (task);
    ConnectContext            *ctx = g_task_get_task_data (task);
    g_autoptr(GError)          error = NULL;
    guint                      last = ctx->table_cmds->len - 1;

    if (!mm_base_modem_at_command_full_finish (modem, res, &error)) {
        if (ctx->apn_cmd == 0) {
            mm_broadband_modem_mtk_eccci_end_table_write (ctx->modem, ctx, ctx->ims, NULL, FALSE);
            if (ctx->ims) {
                connect_fail (task, g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                                 "APN table not writable: %s", error->message));
                return;
            }
            mm_obj_warn (self, "AT+EAPNLOCK=1 failed (%s): APN table left unchanged", error->message);
            connect_next (task);
            return;
        }
        mm_obj_warn (self, "APN table command %u of %u failed (%s), continuing",
                     ctx->apn_cmd + 1, ctx->table_cmds->len, error->message);
        if (ctx->apn_cmd != 1 && ctx->apn_cmd != last)
            ctx->apn_table_ok = FALSE;
    }
    if (++ctx->apn_cmd < ctx->table_cmds->len) {
        connect_step (task); /* same step, next command */
        return;
    }
    mm_broadband_modem_mtk_eccci_end_table_write (ctx->modem, ctx, ctx->ims, ctx->entry, ctx->apn_table_ok);
    if (ctx->ims && !ctx->apn_table_ok) {
        connect_fail (task, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                                 "APN for IMS not accepted by the modem"));
        return;
    }
    connect_next (task);
}

/* --- 1a. packet service attach ----------------------------------------- */

static MMModem3gppPacketServiceState
packet_service_state (ConnectContext *ctx)
{
    MMModem3gppPacketServiceState state = MM_MODEM_3GPP_PACKET_SERVICE_STATE_UNKNOWN;

    g_object_get (ctx->modem, MM_IFACE_MODEM_3GPP_PACKET_SERVICE_STATE, &state, NULL);
    return state;
}

static void
attach_wait_ready (MMIfaceModem3gpp *modem,
                   GAsyncResult     *res,
                   GTask            *task)
{
    MMBroadbandBearerMtkEccci *self = g_task_get_source_object (task);
    ConnectContext            *ctx = g_task_get_task_data (task);
    g_autoptr(GError)          error = NULL;

    if (mm_iface_modem_3gpp_wait_for_packet_service_state_finish (modem, res, &error) ==
        MM_MODEM_3GPP_PACKET_SERVICE_STATE_ATTACHED) {
        mm_obj_dbg (self, "attached for packet service");
        ctx->attach_waits = 0;
    } else if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        ctx->attach_waits = 0;
    } else if (ctx->attach_waits)
        ctx->attach_waits--;
    /* connect_step() handles a cancellation and the next wait */
    connect_step (task);
}

static void
ims_operators_known (ConnectContext *ctx)
{
    g_object_set_data_full (G_OBJECT (ctx->modem), IMS_OPERATORS_TAG, g_strdup (ctx->ims_operators), g_free);
}

static void
ims_operators_set_ready (MMBaseModem  *modem,
                         GAsyncResult *res,
                         GTask        *task)
{
    MMBroadbandBearerMtkEccci *self = g_task_get_source_object (task);
    g_autoptr(GError)          error = NULL;

    /* the bearer is of use without it: imsd registers by itself, and calls go circuit switched */
    if (!mm_base_modem_at_command_full_finish (modem, res, &error))
        mm_obj_warn (self, "couldn't add the operator of the SIM card for IMS: %s", error->message);
    else {
        mm_obj_msg (self, "operator of the SIM card added for IMS");
        ims_operators_known (g_task_get_task_data (task));
    }
    connect_step (task);
}

static void
ims_operators_ready (MMBaseModem  *modem,
                     GAsyncResult *res,
                     GTask        *task)
{
    ConnectContext   *ctx = g_task_get_task_data (task);
    g_autofree gchar *cmd = NULL;
    const gchar      *response;

    /* an error: written all the same, that has a reply of its own */
    response = mm_base_modem_at_command_full_finish (modem, res, NULL);
    if (mm_mtk_eccci_ims_operators_are_set (response, ctx->ims_operators)) {
        ims_operators_known (ctx);
        connect_step (task);
        return;
    }
    cmd = g_strdup_printf ("+ECFGSET=\"mncmcc_whitelist\",\"%s\"", ctx->ims_operators);
    connect_at (task, cmd, 5, (GAsyncReadyCallback) ims_operators_set_ready);
}

/* FALSE: nothing to ask */
static gboolean
ims_operators_check (GTask *task)
{
    ConnectContext       *ctx = g_task_get_task_data (task);
    g_autoptr(MMBaseSim)  sim = NULL;

    if (ctx->ims_operators)
        return FALSE;
    g_object_get (ctx->modem, MM_IFACE_MODEM_SIM, &sim, NULL);
    if (sim)
        ctx->ims_operators = mm_mtk_eccci_ims_operators (mm_gdbus_sim_get_operator_identifier (MM_GDBUS_SIM (sim)));
    if (!ctx->ims_operators) {
        mm_obj_warn (g_task_get_source_object (task), "the operator of the SIM card is not known: IMS may stay off in the modem");
        return FALSE;
    }
    if (g_strcmp0 (g_object_get_data (G_OBJECT (ctx->modem), IMS_OPERATORS_TAG), ctx->ims_operators) == 0)
        return FALSE;
    connect_at (task, "+ECFGGET=\"mncmcc_whitelist\"", 5, (GAsyncReadyCallback) ims_operators_ready);
    return TRUE;
}

static void
ims_switch_ready (MMBaseModem  *modem,
                  GAsyncResult *res,
                  GTask        *task)
{
    MMBroadbandBearerMtkEccci *self = g_task_get_source_object (task);
    g_autoptr(GError)          error = NULL;

    /* it may be on already; if not, the activation tells */
    if (!mm_base_modem_at_command_full_finish (modem, res, &error))
        mm_obj_warn (self, "AT" IMS_SWITCH " failed: %s", error->message);
    connect_next (task);
}

static void
edallow_ready (MMBaseModem  *modem,
               GAsyncResult *res,
               GTask        *task)
{
    ConnectContext   *ctx = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;

    if (mm_base_modem_at_command_full_finish (modem, res, &error)) {
        connect_next (task);
        return;
    }

    /* The other SIM has not yet released packet service. Do not send
     * EAPNACT or make NM downgrade the IP family during the handover. */
    if (g_error_matches (error, MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_UNKNOWN) &&
        g_str_has_suffix (error->message, ": 4117") &&
        g_get_monotonic_time () < ctx->edallow_deadline) {
        ctx->step_wait_id = g_timeout_add_seconds (2, (GSourceFunc) retry_step_cb, task);
        return;
    }
    connect_fail (task, g_steal_pointer (&error));
}

/* --- Identify a PDN by its APN ------------------------------------------ */

/*
 * Two cases need the PDN id of the requested APN from the modem:
 *
 * The activation was answered with OK, but no +CGEV: ME PDN ACT named the
 * id. Nothing is assumed then: the active ids are read (AT+CGACT?) and the
 * one whose APN (AT+CGCONTRDP=<id>) is the requested one is used.
 *
 * The activation was refused with +CME ERROR: 5847 while the modem is
 * marked (this object took it with the radio on, or an activation was left
 * with an unknown id). The modem counts PDNs for the AT side of the SIM,
 * not for a process, and refuses an APN the AT side already uses. Only the
 * PDN of that APN is released (AT+EAPNACT=0 gives up the use of the AT side
 * only), after a running call, and the activation is tried once more. IMS
 * and the internet are marked separately: after a restart each of the two
 * bearers releases its own old PDN.
 *
 * Without exactly one matching PDN the attempt fails and can be repeated.
 */

static void
inherited_deactivate_ready (MMBaseModem  *modem,
                            GAsyncResult *res,
                            GTask        *task)
{
    ConnectContext   *ctx = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;

    if (!mm_base_modem_at_command_full_finish (modem, res, &error)) {
        connect_fail (task, g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_RETRY,
                                         "couldn't release inherited PDN: %s", error->message));
        return;
    }
    /* Retry activation once. A second refusal cannot trigger another release. */
    mm_broadband_modem_mtk_eccci_set_pdn_inherited (ctx->modem, ctx->ims, FALSE);
    connect_step (task);
}

static void
release_if_idle_ready (MMBaseModem  *modem,
                       GAsyncResult *res,
                       GTask        *task)
{
    ConnectContext   *ctx = g_task_get_task_data (task);
    g_autofree gchar *cmd = NULL;
    const gchar      *response;
    GError           *error = NULL;

    response = mm_base_modem_at_command_full_finish (modem, res, &error);
    if (!response) {
        connect_fail (task, error);
        return;
    }
    if (response[strspn (response, " \t\r\n")] ||
        !mm_broadband_modem_mtk_eccci_get_pdn_inherited (ctx->modem, ctx->ims)) {
        connect_fail (task, g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_RETRY,
                                         "modem state changed during PDN recovery"));
        return;
    }
    if (g_cancellable_is_cancelled (g_task_get_cancellable (task))) {
        connect_step (task);
        return;
    }
    cmd = g_strdup_printf ("+EAPNACT=0,%d,1", ctx->candidate);
    connect_at (task, cmd, 20, (GAsyncReadyCallback) inherited_deactivate_ready);
}

/* A successful activation may have no CID yet. Retry identification
 * once, accepting a late +CGEV without issuing another activation. */
static void
pdn_lookup_failed (GTask  *task,
                   GError *error)
{
    ConnectContext *ctx = g_task_get_task_data (task);

    if (ctx->activated && !ctx->lookup_retried &&
        !g_cancellable_is_cancelled (g_task_get_cancellable (task))) {
        ctx->lookup_retried = TRUE;
        ctx->pending = NULL;
        g_clear_pointer (&ctx->contexts, mm_3gpp_pdp_context_active_list_free);
        g_error_free (error);
        ctx->step_wait_id = g_timeout_add_seconds (1, (GSourceFunc) aid_wait_cb, task);
        return;
    }
    connect_fail (task, error);
}

static void inspect_next_pdn (GTask *task);

static void
pdn_details_ready (MMBaseModem  *modem,
                   GAsyncResult *res,
                   GTask        *task)
{
    ConnectContext         *ctx = g_task_get_task_data (task);
    MM3gppPdpContextActive *pdp = ctx->pending->data;
    const gchar            *response;
    g_auto(GStrv)           lines = NULL;
    GError                 *error = NULL;
    gint                    match = -1;
    guint                   i;

    response = mm_base_modem_at_command_full_finish (modem, res, &error);
    if (strict (ctx)) {
        /* contexts of others, also the ones for the media of an IMS call: what does not have the APN is not of interest */
        g_autoptr(MMMtkEccciPdnDetails) details = NULL;

        g_clear_error (&error);
        if (response)
            details = mm_mtk_eccci_pdn_details_new (response, pdp->cid);
        if (details && details->apn && !details->apn_differs && mm_mtk_eccci_apn_matches (ctx->apn, details->apn)) {
            if (ctx->candidate >= 0)
                goto invalid;
            ctx->candidate = pdp->cid;
        }
        ctx->pending = ctx->pending->next;
        inspect_next_pdn (task);
        return;
    }
    if (!response) {
        pdn_lookup_failed (task, error);
        return;
    }
    lines = g_strsplit_set (response, "\r\n", -1);
    for (i = 0; lines[i]; i++) {
        g_auto(GStrv) fields = NULL;
        guint         id;
        gboolean      current;

        if (!g_str_has_prefix (lines[i], "+CGCONTRDP:"))
            continue;
        fields = mm_mtk_eccci_split_fields (lines[i], "+CGCONTRDP:");
        if (g_strv_length (fields) < 3 || !mm_get_uint_from_str (fields[0], &id) ||
            id != pdp->cid || !fields[2][0])
            goto invalid;
        current = mm_mtk_eccci_apn_matches (ctx->apn, fields[2]);
        if (match >= 0 && current != match)
            goto invalid;
        match = current;
    }
    if (match < 0 || (match && ctx->candidate >= 0))
        goto invalid;
    if (match)
        ctx->candidate = pdp->cid;
    ctx->pending = ctx->pending->next;
    inspect_next_pdn (task);
    return;

invalid:
    connect_fail (task, g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_RETRY,
                                     "ambiguous or missing PDN details for CID %u", pdp->cid));
}

static void
inspect_next_pdn (GTask *task)
{
    ConnectContext *ctx = g_task_get_task_data (task);

    /* strict, activated: first find out what has to be released */
    if (!(strict (ctx) && ctx->activated) && g_cancellable_is_cancelled (g_task_get_cancellable (task))) {
        connect_step (task);
        return;
    }
    for (; ctx->pending; ctx->pending = ctx->pending->next) {
        MM3gppPdpContextActive *pdp = ctx->pending->data;
        g_autofree gchar       *cmd = NULL;

        if (!pdp->active)
            continue;
        if (pdp->cid > G_MAXINT) {
            connect_fail (task, g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "invalid PDN id"));
            return;
        }
        cmd = g_strdup_printf ("+CGCONTRDP=%u", pdp->cid);
        connect_at (task, cmd, 5, (GAsyncReadyCallback) pdn_details_ready);
        return;
    }
    g_clear_pointer (&ctx->contexts, mm_3gpp_pdp_context_active_list_free);
    ctx->searched = TRUE;
    if (ctx->candidate < 0 && ctx->activated && ctx->hint >= 0 &&
        !bearer_with_aid (g_task_get_source_object (task), ctx->modem, ctx->hint))
        ctx->candidate = ctx->hint;
    if (ctx->candidate < 0) {
        pdn_lookup_failed (task, g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_RETRY,
                                              "no active PDN matches the requested APN"));
        return;
    }
    if (ctx->activated) {
        ctx->aid = ctx->candidate;
        if (strict (ctx)) {
            /* its details from the beginning, also after another PDN was looked at */
            ctx->step = CONNECT_STEP_STRICT_DETAILS;
            connect_step (task);
            return;
        }
        connect_next (task);
        return;
    }
    if (strict (ctx) && bearer_with_aid (g_task_get_source_object (task), ctx->modem, ctx->candidate)) {
        connect_fail (task, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                                 "another bearer uses the APN"));
        return;
    }
    /* A call may have arrived during activation or the lookup. */
    connect_at (task, "+CLCC", 5, (GAsyncReadyCallback) release_if_idle_ready);
}

static void
cgact_query_ready (MMBaseModem  *modem,
                   GAsyncResult *res,
                   GTask        *task)
{
    ConnectContext *ctx = g_task_get_task_data (task);
    GError         *error = NULL;
    const gchar    *response;

    response = mm_base_modem_at_command_full_finish (modem, res, &error);
    if (response)
        ctx->contexts = mm_3gpp_parse_cgact_read_response (response, &error);
    if (error) {
        pdn_lookup_failed (task, error);
        return;
    }
    ctx->candidate = -1;
    ctx->pending = ctx->contexts;
    inspect_next_pdn (task);
}

/* --- state machine ------------------------------------------------------ */

/* Voice.Calls may still be empty while MM is rediscovering a live
 * call. On 2G the modem can report attached but block PDN release. */
static void
inherited_calls_ready (MMBaseModem  *modem,
                       GAsyncResult *res,
                       GTask        *task)
{
    ConnectContext *ctx = g_task_get_task_data (task);
    const gchar    *response;
    GError         *error = NULL;
    gboolean        refused;

    response = mm_base_modem_at_command_full_finish (modem, res, &error);
    /* refused during a call over IMS that the modem has a part in; the IMS service ends it, for its channel is gone */
    refused = g_error_matches (error, MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_UNKNOWN);
    if (!response && !refused) {
        connect_fail (task, error);
        return;
    }
    g_clear_error (&error);
    if (refused || response[strspn (response, " \t\r\n")]) {
        if (g_get_monotonic_time () >= ctx->recovery_deadline) {
            connect_fail (task, g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_RETRY,
                                             "call still in progress during PDN recovery"));
            return;
        }
        ctx->step_wait_id = g_timeout_add_seconds (3, (GSourceFunc) retry_step_cb, task);
        return;
    }
    connect_next (task);
}

static void
connect_step (GTask *task)
{
    MMBroadbandBearerMtkEccci *self = g_task_get_source_object (task);
    ConnectContext            *ctx = g_task_get_task_data (task);
    GCancellable              *cancellable = g_task_get_cancellable (task);
    g_autofree gchar          *cmd = NULL;

    if (self->priv->pending_down) {
        connect_fail (task, g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                         "PDN %d went down again while it was set up", ctx->aid));
        return;
    }
    /* Not in the middle: neither with half an APN table, which is the one of
     * the other bearers, too, nor with an active PDN nobody knows the id of. */
    if (cancellable && g_cancellable_is_cancelled (cancellable) &&
        !(strict (ctx) && ((ctx->step == CONNECT_STEP_APN_TABLE && ctx->table_cmds) ||
                           (ctx->activated && !ctx->identified)))) {
        connect_fail (task, g_error_new (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                         "connection attempt cancelled"));
        return;
    }

    switch (ctx->step) {
    case CONNECT_STEP_FIRST:
        mm_obj_dbg (self, "connecting: APN '%s', %s",
                    mm_log_str_personal_info (ctx->apn), ctx->protocol);
        ctx->step++;
        /* fall through */

    case CONNECT_STEP_APN_TABLE:
        if (!ctx->table_cmds) {
            if (strict (ctx) && mm_broadband_modem_mtk_eccci_is_table_busy (ctx->modem)) {
                ctx->step_wait_id = g_timeout_add (TABLE_WAIT_MS, (GSourceFunc) retry_step_cb, task);
                return;
            }
            ctx->table_cmds = mm_broadband_modem_mtk_eccci_begin_table_write (ctx->modem, ctx, ctx->ims, ctx->entry);
            if (!ctx->table_cmds) {
                mm_obj_dbg (self, "APN table already set up for this APN");
                ctx->step++;
                connect_step (task);
                return;
            }
            mm_obj_dbg (self, "updating the APN table (attach APN kept)");
        }
        connect_at (task, g_ptr_array_index (ctx->table_cmds, ctx->apn_cmd), 10,
                    (GAsyncReadyCallback) apn_table_ready);
        return;

    case CONNECT_STEP_EDALLOW:
        /* not for IMS, see the beginning of this file */
        if (ctx->ims) {
            if (ims_operators_check (task))
                return;
            connect_at (task, IMS_SWITCH, 5, (GAsyncReadyCallback) ims_switch_ready);
            return;
        }
        /* Keep the same bearer and its requested IP family for up to 30 s. */
        if (!ctx->edallow_deadline)
            ctx->edallow_deadline = g_get_monotonic_time () + 30 * G_USEC_PER_SEC;
        connect_at (task, "+EDALLOW=1", 5, (GAsyncReadyCallback) edallow_ready);
        return;

    case CONNECT_STEP_INHERITED:
        if (mm_broadband_modem_mtk_eccci_get_pdn_inherited (ctx->modem, ctx->ims)) {
            if (!ctx->recovery_deadline)
                ctx->recovery_deadline = g_get_monotonic_time () + 90 * G_USEC_PER_SEC;
            connect_at (task, "+CLCC", 5, (GAsyncReadyCallback) inherited_calls_ready);
            return;
        }
        ctx->step++;
        /* fall through */

    case CONNECT_STEP_WAIT_ATTACH:
        /* before the first attempt only when known to be detached, before
         * a retry also when unknown */
        if (ctx->attach_waits > 0 &&
            (packet_service_state (ctx) == MM_MODEM_3GPP_PACKET_SERVICE_STATE_DETACHED ||
             (ctx->retried && packet_service_state (ctx) != MM_MODEM_3GPP_PACKET_SERVICE_STATE_ATTACHED))) {
            mm_obj_dbg (self, "not attached for packet service: waiting (%u s left)", ctx->attach_waits * 10);
            mm_iface_modem_3gpp_wait_for_packet_service_state (MM_IFACE_MODEM_3GPP (ctx->modem),
                                                               MM_MODEM_3GPP_PACKET_SERVICE_STATE_ATTACHED,
                                                               cancellable,
                                                               (GAsyncReadyCallback) attach_wait_ready,
                                                               task);
            return;
        }
        ctx->attach_waits = 0;
        ctx->step++;
        /* fall through */

    case CONNECT_STEP_ACTIVATE:
        if (ctx->ims) {
            GError *error = NULL;

            if (!secure_net_ports (self, ctx, &error)) {
                connect_fail (task, error);
                return;
            }
        }
        ctx->pdn_seq0 = read_eccci_param ("pdn_seq");
        g_clear_pointer (&ctx->activation, mm_broadband_modem_mtk_eccci_activation_free);
        ctx->activation = mm_broadband_modem_mtk_eccci_activation_new (ctx->modem, ctx->ims);
        mm_broadband_modem_mtk_eccci_pdn_act_watch (ctx->modem, ctx->primary);
        if (!ctx->short_form)
            cmd = g_strdup_printf ("+EAPNACT=1,\"%s\",\"%s\",0,,\"dnn=%s\",,0", ctx->apn,
                                   ctx->ims ? "ims" : "default", ctx->apn);
        else
            cmd = g_strdup_printf ("+EAPNACT=1,\"%s\",\"%s\",0", ctx->apn, ctx->ims ? "ims" : "default");
        connect_at (task, cmd, EAPNACT_TIMEOUT, (GAsyncReadyCallback) activate_ready);
        return;

    case CONNECT_STEP_AID:
        if (ctx->aid >= 0) {
            connect_next (task);
            return;
        }
        if (ctx->aid_wait_tries < AID_WAIT_TRIES && !strict (ctx)) {
            ctx->step_wait_id = g_timeout_add (AID_WAIT_MS, (GSourceFunc) aid_wait_cb, task);
            return;
        }
        mm_obj_dbg (self, "no +CGEV: ME PDN ACT, asking AT+CGACT?");
        connect_at (task, "+CGACT?", 5, (GAsyncReadyCallback) cgact_query_ready);
        return;

    case CONNECT_STEP_STRICT_DETAILS:
        if (strict (ctx)) {
            if (ctx->aid < 0) {
                connect_at (task, "+CGACT?", 5, (GAsyncReadyCallback) cgact_query_ready);
                return;
            }
            cmd = g_strdup_printf ("+CGCONTRDP=%d", ctx->aid);
            connect_at (task, cmd, 10, (GAsyncReadyCallback) strict_details_ready);
            return;
        }
        ctx->step++;
        /* fall through */

    case CONNECT_STEP_STRICT_CGPADDR:
        if (ctx->identified && ((!ctx->ipv4 && !ctx->ipv6) || ctx->ask_addresses)) {
            ctx->ask_addresses = FALSE;
            ctx->all_addresses = TRUE;
            cmd = g_strdup_printf ("+CGPADDR=%d", ctx->aid);
            connect_at (task, cmd, 5, (GAsyncReadyCallback) cgpaddr_ready);
            return;
        }
        ctx->step++;
        /* fall through */

    case CONNECT_STEP_IFST:
        if (strict (ctx)) {
            /* a bearer for IMS started in the meantime */
            if (!ctx->identified && ctx->trans_id < 0) {
                ctx->step = CONNECT_STEP_STRICT_DETAILS;
                connect_step (task);
                return;
            }
            if (ctx->trans_id < 0) {
                switch (mm_broadband_modem_mtk_eccci_eif_take_matching (
                            ctx->activation, ctx->ipv4, ctx->ipv6,
                            ctx->all_addresses || (ctx->ipv4 && ctx->ipv6), ctx->eif_wait_tries >= EIF_WAIT_TRIES,
                            &ctx->trans_id, &ctx->eif_type, &ctx->mtu)) {
                case MM_MTK_ECCCI_EIF_TAKEN:
                    mm_obj_msg (self, "+EIF: interface id %d is the one of PDN %d", ctx->trans_id, ctx->aid);
                    break;
                case MM_MTK_ECCCI_EIF_INCOMPLETE:
                    ctx->ask_addresses = TRUE;
                    ctx->step = CONNECT_STEP_STRICT_CGPADDR;
                    connect_step (task);
                    return;
                case MM_MTK_ECCCI_EIF_SHARED:
                    mm_obj_dbg (self, "+EIF: the interface of PDN %d cannot be told from another one", ctx->aid);
                    if (ctx->ims) {
                        connect_fail (task, g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_RETRY,
                                                         "PDN %d gives way: its interface cannot be told from another one",
                                                         ctx->aid));
                        return;
                    }
                    break;
                case MM_MTK_ECCCI_EIF_NONE:
                default:
                    break;
                }
            }
        } else if (ctx->trans_id < 0 &&
            mm_broadband_modem_mtk_eccci_eif_take (ctx->modem, &ctx->trans_id, &ctx->eif_type, &ctx->mtu))
            mm_obj_msg (self, "+EIF: interface id %d from the network channel", ctx->trans_id);
        if (ctx->trans_id >= 0) {
            connect_next (task);
            return;
        }
        /* dual SIM: the report may come shortly after the answer */
        if ((strict (ctx) || mm_broadband_modem_mtk_eccci_has_nw_urc_port (ctx->modem)) &&
            ctx->eif_wait_tries < EIF_WAIT_TRIES) {
            ctx->eif_wait_tries++;
            ctx->step_wait_id = g_timeout_add (EIF_WAIT_MS, (GSourceFunc) retry_step_cb, task);
            return;
        }
        if (mm_broadband_modem_mtk_eccci_has_nw_urc_port (ctx->modem))
            mm_obj_msg (self, "no +EIF on the network channel within %u ms", EIF_WAIT_TRIES * EIF_WAIT_MS);
        /* The modem answers AT+EPDN=<aid>,"ifst" only once the interface is
         * confirmed as up, which needs its id: with the reports on a channel
         * of their own it only holds up the command channel. */
        if (strict (ctx) && mm_broadband_modem_mtk_eccci_has_nw_urc_port (ctx->modem)) {
            connect_next (task);
            return;
        }
        cmd = g_strdup_printf ("+EPDN=%d,\"ifst\",%u", ctx->aid, ctx->pdn_class + 16);
        connect_at (task, cmd, 3, (GAsyncReadyCallback) ifst_ready);
        return;

    case CONNECT_STEP_DATA_PORT:
        if (!select_data_port (self, ctx)) {
            /* of the other bearer, or of nobody: not to be taken down here */
            if (strict (ctx) && ctx->trans_id >= 0 && bearer_with_netif (self, ctx->trans_id % 100))
                ctx->trans_id = -1;
            connect_fail (task, g_error_new (MM_CORE_ERROR, MM_CORE_ERROR_NOT_FOUND,
                                             "PDN %d is active, but no matching ccmni net port "
                                             "(transIntfId %d) belongs to this modem",
                                             ctx->aid, ctx->trans_id));
            return;
        }
        mm_obj_dbg (self, "PDN %d uses %s (transIntfId %d, MTU %u)",
                    ctx->aid, mm_port_get_device (ctx->data), ctx->trans_id, ctx->mtu);
        if (strict (ctx))
            self->priv->pending_eif_id = ctx->trans_id;
        g_clear_pointer (&ctx->activation, mm_broadband_modem_mtk_eccci_activation_free);
        if (ctx->ims) {
            GError *error = NULL;

            clear_netdev (&self->priv->netdev);
            self->priv->netdev = mm_ims_netdev_mtk_eccci_new (mm_port_get_device (ctx->data), &error);
            /* without a device there is nothing that could get a route */
            if (!self->priv->netdev && !g_error_matches (error, MM_CORE_ERROR, MM_CORE_ERROR_NOT_FOUND)) {
                connect_fail (task, error);
                return;
            }
            g_clear_error (&error);
            g_clear_pointer (&self->priv->candidates, g_ptr_array_unref);
        } else
            mm_ims_netdev_mtk_eccci_give_back (mm_port_get_device (ctx->data));
        connect_next (task);
        return;

    case CONNECT_STEP_EIF_UP:
        if (ctx->trans_id < 0) {
            connect_next (task);
            return;
        }
        cmd = g_strdup_printf ("+EIF=%d,\"ifst\",\"up\",%u", ctx->trans_id,
                               ctx->eif_type ? ctx->eif_type : 1);
        mm_base_modem_at_command_full (MM_BASE_MODEM (ctx->modem),
                                       MM_IFACE_PORT_AT (eif_port (MM_BASE_MODEM (ctx->modem), ctx->primary)),
                                       cmd, 5, FALSE, FALSE, NULL,
                                       (GAsyncReadyCallback) eif_up_ready, task);
        return;

    case CONNECT_STEP_EPDN_ADDR:
        if (ctx->identified && has_addresses (ctx)) {
            connect_next (task);
            return;
        }
        cmd = g_strdup_printf ("+EPDN=%d,\"addr\"", ctx->aid);
        connect_at (task, cmd, 10, (GAsyncReadyCallback) epdn_addr_ready);
        return;

    case CONNECT_STEP_CGPADDR:
        if (has_addresses (ctx)) {
            connect_next (task);
            return;
        }
        cmd = g_strdup_printf ("+CGPADDR=%d", ctx->aid);
        connect_at (task, cmd, 5, (GAsyncReadyCallback) cgpaddr_ready);
        return;

    case CONNECT_STEP_CGCONTRDP:
        if (ctx->identified) {
            connect_next (task);
            return;
        }
        cmd = g_strdup_printf ("+CGCONTRDP=%d", ctx->aid);
        connect_at (task, cmd, 10, (GAsyncReadyCallback) cgcontrdp_ready);
        return;

    case CONNECT_STEP_LAST:
        connect_finish_success (task);
        return;

    default:
        g_assert_not_reached ();
    }
}

static MMBearerConnectResult *
connect_3gpp_finish (MMBroadbandBearer  *self,
                     GAsyncResult       *res,
                     GError            **error)
{
    return g_task_propagate_pointer (G_TASK (res), error);
}

/* IP families as bits: 1 IPv4, 2 IPv6 */
static guint
family_bits (MMBearerIpFamily family)
{
    switch (family) {
    case MM_BEARER_IP_FAMILY_IPV4:
        return 1;
    case MM_BEARER_IP_FAMILY_IPV6:
        return 2;
    case MM_BEARER_IP_FAMILY_IPV4V6:
    case MM_BEARER_IP_FAMILY_ANY:
    case MM_BEARER_IP_FAMILY_NONE:
    default:
        return 3;
    }
}

static guint
family_bits_of_protocol (const gchar *protocol)
{
    if (g_str_equal (protocol, "IPV6"))
        return 2;
    if (g_str_equal (protocol, "IPV4V6"))
        return 3;
    return 1;
}

static gboolean
string_usable (const gchar *str)
{
    /* goes into quoted AT parameters and the ';' separated APN settings */
    return !str || (!strchr (str, '"') && !strchr (str, ';') && !strchr (str, '\r') && !strchr (str, '\n'));
}

static void
connect_3gpp (MMBroadbandBearer   *_self,
              MMBroadbandModem    *modem,
              MMPortSerialAt      *primary,
              MMPortSerialAt      *secondary,
              GCancellable        *cancellable,
              GAsyncReadyCallback  callback,
              gpointer             user_data)
{
    MMBroadbandBearerMtkEccci *self = MM_BROADBAND_BEARER_MTK_ECCCI (_self);
    MMBearerProperties        *config;
    MMBearerAllowedAuth        auth;
    MMBearerIpFamily           ip_type;
    ConnectContext            *ctx;
    GTask                     *task;
    const gchar               *apn;
    const gchar               *ia_apn = NULL;
    const gchar               *ia_protocol = NULL;
    gboolean                   is_attach_apn;

    g_assert (primary != NULL);
    task = g_task_new (self, cancellable, callback, user_data);

    if (!MM_IS_BROADBAND_MODEM_MTK_ECCCI (modem)) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "unexpected modem type");
        g_object_unref (task);
        return;
    }

    config = mm_base_bearer_peek_config (MM_BASE_BEARER (self));
    apn = mm_bearer_properties_get_apn (config);
    mm_broadband_modem_mtk_eccci_get_attach_apn (MM_BROADBAND_MODEM_MTK_ECCCI (modem), &ia_apn, &ia_protocol);
    if (self->priv->ims && (!apn || !apn[0] || g_ascii_strcasecmp (apn, ia_apn) == 0)) {
        /* else the PDN of the attach would be shared with the internet */
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS,
                                 "a bearer for IMS needs an APN of its own");
        g_object_unref (task);
        return;
    }
    if (!apn || !apn[0]) {
        /* no APN in the connection: the attach APN of the SIM */
        mm_obj_dbg (self, "no APN given: using the attach APN");
        apn = ia_apn;
    }
    if (!apn || !apn[0]) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS,
                                 "no APN: the connection gives none and the SIM has no attach APN");
        g_object_unref (task);
        return;
    }
    if (!string_usable (apn) ||
        !string_usable (mm_bearer_properties_get_user (config)) ||
        !string_usable (mm_bearer_properties_get_password (config))) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS,
                                 "APN, user or password contain characters the modem cannot take (\" ; or line breaks)");
        g_object_unref (task);
        return;
    }

    /* The modem has an APN active only once per SIM, and the bearers are told apart by it */
    if (self->priv->ims || mm_broadband_modem_mtk_eccci_get_ims_used ()) {
        MMBroadbandModemMtkEccci *mtk = MM_BROADBAND_MODEM_MTK_ECCCI (modem);
        const gchar              *other = mm_broadband_modem_mtk_eccci_get_table_apn (mtk, !self->priv->ims);

        if (apn_in_use (self, mtk, apn)) {
            g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                     "the APN is in use by another bearer of this SIM");
            g_object_unref (task);
            return;
        }
        /* left by an earlier bearer of the other kind */
        if (other && g_ascii_strcasecmp (other, apn) == 0)
            mm_broadband_modem_mtk_eccci_forget_table_apn (mtk, !self->priv->ims);
    }
    if (self->priv->ims && !mm_broadband_modem_mtk_eccci_peek_net_port (MM_BROADBAND_MODEM_MTK_ECCCI (modem), "ccmni0")) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "no net ports: the modem object of the data SIM is not there");
        g_object_unref (task);
        return;
    }
    if (self->priv->ims)
        mm_broadband_modem_mtk_eccci_set_ims_used ();
    g_free (self->priv->apn);
    self->priv->apn = g_strdup (apn);
    g_clear_pointer (&self->priv->pdn_apn, g_free);
    self->priv->pending_eif_id = -1;
    self->priv->pending_down = FALSE;

    ctx = g_slice_new0 (ConnectContext);
    ctx->ims = self->priv->ims;
    ctx->modem = MM_BROADBAND_MODEM_MTK_ECCCI (g_object_ref (modem));
    ctx->primary = g_object_ref (primary);
    ctx->step = CONNECT_STEP_FIRST;
    ctx->apn = g_strdup (apn);
    ctx->user = g_strdup (mm_bearer_properties_get_user (config));
    ctx->password = g_strdup (mm_bearer_properties_get_password (config));
    ctx->aid = -1;
    ctx->trans_id = -1;
    ctx->pdn_seq0 = -1;
    ctx->apn_table_ok = TRUE;
    ctx->attach_waits = ATTACH_WAITS_BEFORE;
    ctx->dns4 = g_ptr_array_new_with_free_func (g_free);
    ctx->dns6 = g_ptr_array_new_with_free_func (g_free);
    ctx->pcscf4 = g_ptr_array_new_with_free_func (g_free);
    ctx->pcscf6 = g_ptr_array_new_with_free_func (g_free);
    ctx->signalling = -1;
    ctx->hint = -1;
    g_task_set_task_data (task, ctx, (GDestroyNotify) connect_context_free);

    /* the attach APN: its PDN is reused, whatever credentials are given (the attach goes without them) */
    is_attach_apn = (g_ascii_strcasecmp (apn, ia_apn) == 0);
    if (is_attach_apn) {
        guint want, have, both;

        /* the PDN type of the attach APN entry; never rewritten here */
        g_free (ctx->apn);
        ctx->apn = g_strdup (ia_apn);
        have = family_bits_of_protocol (ia_protocol);
        /* a literal: the modem's string may be replaced at the next power-up */
        ctx->protocol = (have == 3) ? "IPV4V6" : (have == 2) ? "IPV6" : "IP";
        want = family_bits (mm_bearer_properties_get_ip_type (config));
        both = want & have;
        if (!both) {
            g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                                     "the attach APN is set up as %s, the requested IP type is not available "
                                     "(the initial EPS bearer settings set it)", ia_protocol);
            g_object_unref (task);
            return;
        }
        ctx->ip_family = (both == 3) ? MM_BEARER_IP_FAMILY_IPV4V6 :
                         (both == 2) ? MM_BEARER_IP_FAMILY_IPV6 : MM_BEARER_IP_FAMILY_IPV4;
        ctx->pdn_class = (have == 3) ? 4 : (have == 2) ? 2 : 1;
        ctx->authtype = 0;
        connect_step (task);
        return;
    }

    ip_type = mm_bearer_properties_get_ip_type (config);
    /* IMS is IPv6 in many networks: whatever the network gives unless asked otherwise */
    if (ctx->ims && (ip_type == MM_BEARER_IP_FAMILY_NONE || ip_type == MM_BEARER_IP_FAMILY_ANY))
        ip_type = MM_BEARER_IP_FAMILY_IPV4V6;
    switch (ip_type) {
    case MM_BEARER_IP_FAMILY_IPV6:
        ctx->ip_family = MM_BEARER_IP_FAMILY_IPV6;
        ctx->protocol = "IPV6";
        ctx->pdn_class = 2;
        break;
    case MM_BEARER_IP_FAMILY_IPV4V6:
        ctx->ip_family = MM_BEARER_IP_FAMILY_IPV4V6;
        ctx->protocol = "IPV4V6";
        ctx->pdn_class = 4;
        break;
    case MM_BEARER_IP_FAMILY_IPV4:
    case MM_BEARER_IP_FAMILY_NONE:
    case MM_BEARER_IP_FAMILY_ANY:
    default:
        /* plain IPv4 for an APN of its own unless asked otherwise */
        ctx->ip_family = MM_BEARER_IP_FAMILY_IPV4;
        ctx->protocol = "IP";
        ctx->pdn_class = 1;
        break;
    }

    /* authtype: 0 none, 1 PAP, 2 CHAP, 3 PAP or CHAP */
    auth = mm_bearer_properties_get_allowed_auth (config);
    if (!ctx->user || !ctx->user[0] || auth == MM_BEARER_ALLOWED_AUTH_NONE)
        ctx->authtype = 0;
    else if (auth == MM_BEARER_ALLOWED_AUTH_PAP)
        ctx->authtype = 1;
    else if (auth == MM_BEARER_ALLOWED_AUTH_CHAP)
        ctx->authtype = 2;
    else
        ctx->authtype = 3;

    ctx->entry = mm_broadband_modem_mtk_eccci_apn_entry_new (ctx->ims, ctx->apn, ctx->protocol,
                                                             ctx->user, ctx->password, ctx->authtype);
    connect_step (task);
}

/*****************************************************************************/
/* Disconnection */

typedef struct {
    gint                 aid;
    gint                 eif_id;
    MMImsNetdevMtkEccci *netdev;
} DisconnectContext;

static void
disconnect_context_free (DisconnectContext *ctx)
{
    clear_netdev (&ctx->netdev);
    g_free (ctx);
}

/* The PDN is gone. The modem gives the interface to another PDN after the confirmation, so its settings are restored before. */
static void
interface_released (MMBaseModem       *modem,
                    DisconnectContext *ctx)
{
    clear_netdev (&ctx->netdev);
    eif_down (modem, mm_base_modem_peek_port_primary (modem), ctx->eif_id);
}

static gboolean
disconnect_3gpp_finish (MMBroadbandBearer  *self,
                        GAsyncResult       *res,
                        GError            **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static gboolean
error_from_modem (const GError *error)
{
    return (error->domain == MM_MOBILE_EQUIPMENT_ERROR ||
            error->domain == MM_CONNECTION_ERROR);
}

static void
cgact_deactivate_ready (MMBaseModem  *modem,
                        GAsyncResult *res,
                        GTask        *task)
{
    MMBroadbandBearerMtkEccci *self = g_task_get_source_object (task);
    GError                    *error = NULL;

    if (!mm_base_modem_at_command_full_finish (modem, res, &error)) {
        if (!error_from_modem (error)) {
            g_task_return_error (task, error);
            g_object_unref (task);
            return;
        }
        /* the modem answered both commands with an error: the PDN is most
         * likely gone already (network deactivation) */
        mm_obj_warn (self, "AT+CGACT=0 failed too (%s): treating the PDN as down", error->message);
        g_error_free (error);
    }
    interface_released (modem, g_task_get_task_data (task));
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
eapnact_deactivate_ready (MMBaseModem  *modem,
                          GAsyncResult *res,
                          GTask        *task)
{
    MMBroadbandBearerMtkEccci *self = g_task_get_source_object (task);
    DisconnectContext         *ctx = g_task_get_task_data (task);
    g_autoptr(GError)          error = NULL;
    g_autofree gchar          *cmd = NULL;
    MMPortSerialAt            *primary;

    if (mm_base_modem_at_command_full_finish (modem, res, &error)) {
        mm_obj_dbg (self, "PDN %d deactivated", ctx->aid);
        interface_released (modem, ctx);
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    /* AT+CGACT=0 deactivates whatever PDN has the id. The modem has none of
     * the AT side with it (5842), or it is not certain: then left alone. */
    if (mm_broadband_modem_mtk_eccci_get_ims_used () &&
        (error_is_code (error, ": 5842") || (self->priv->ims && error_from_modem (error)))) {
        if (!error_is_code (error, ": 5842")) {
            mm_obj_warn (self, "PDN %d for IMS not released (%s): released at the next attempt", ctx->aid, error->message);
            mm_broadband_modem_mtk_eccci_set_pdn_inherited (MM_BROADBAND_MODEM_MTK_ECCCI (modem), TRUE, TRUE);
            /* still there, maybe: its device stays safe until then */
            if (ctx->netdev) {
                g_clear_pointer (&self->priv->candidates, g_ptr_array_unref);
                self->priv->candidates = g_ptr_array_new_with_free_func ((GDestroyNotify) mm_ims_netdev_mtk_eccci_free);
                g_ptr_array_add (self->priv->candidates, g_steal_pointer (&ctx->netdev));
            }
        } else
            mm_obj_dbg (self, "PDN %d was gone already", ctx->aid);
        interface_released (modem, ctx);
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    mm_obj_info (self, "AT+EAPNACT=0,%d,1 failed (%s), falling back to AT+CGACT=0", ctx->aid, error->message);
    primary = mm_base_modem_peek_port_primary (modem);
    if (!primary) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "primary port gone");
        g_object_unref (task);
        return;
    }
    cmd = g_strdup_printf ("+CGACT=0,%d", ctx->aid);
    mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (primary), cmd, DEACT_TIMEOUT,
                                   FALSE, FALSE, NULL,
                                   (GAsyncReadyCallback) cgact_deactivate_ready, task);
}

static void
disconnect_3gpp (MMBroadbandBearer   *_self,
                 MMBroadbandModem    *modem,
                 MMPortSerialAt      *primary,
                 MMPortSerialAt      *secondary,
                 MMPort              *data,
                 guint                cid,
                 GAsyncReadyCallback  callback,
                 gpointer             user_data)
{
    MMBroadbandBearerMtkEccci *self = MM_BROADBAND_BEARER_MTK_ECCCI (_self);
    DisconnectContext         *ctx;
    GTask                     *task;
    g_autofree gchar          *cmd = NULL;

    task = g_task_new (self, NULL, callback, user_data);
    ctx = g_new0 (DisconnectContext, 1);
    ctx->aid = self->priv->aid >= 0 ? self->priv->aid : (gint) cid;
    ctx->eif_id = self->priv->eif_id;
    ctx->netdev = g_steal_pointer (&self->priv->netdev);
    if (ctx->netdev)
        mm_ims_netdev_mtk_eccci_stop (ctx->netdev);
    g_task_set_task_data (task, ctx, (GDestroyNotify) disconnect_context_free);
    self->priv->aid = -1;
    self->priv->released_eif_id = self->priv->eif_id;
    self->priv->eif_id = -1;

    if (ctx->aid < 0) {
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    cmd = g_strdup_printf ("+EAPNACT=0,%d,1", ctx->aid);
    mm_base_modem_at_command_full (MM_BASE_MODEM (modem), MM_IFACE_PORT_AT (primary), cmd, DEACT_TIMEOUT,
                                   FALSE, FALSE, NULL,
                                   (GAsyncReadyCallback) eapnact_deactivate_ready, task);
}

/*****************************************************************************/

/* Is the PDN of the bearer active? Its id is listed in +CGACT?; strict: and
 * it is still the PDN with the APN of the bearer. */

typedef struct {
    gint   aid;
    gchar *apn; /* NULL: not checked */
} PdnCheck;

static void
pdn_check_free (PdnCheck *check)
{
    g_free (check->apn);
    g_free (check);
}

static MMBearerConnectionStatus
pdn_check_finish (MMBaseBearer  *self,
                  GAsyncResult  *res,
                  GError       **error)
{
    GError *inner_error = NULL;
    gssize  value;

    value = g_task_propagate_int (G_TASK (res), &inner_error);
    if (inner_error) {
        g_propagate_error (error, inner_error);
        return MM_BEARER_CONNECTION_STATUS_UNKNOWN;
    }
    return (MMBearerConnectionStatus) value;
}

static void
pdn_check_apn_ready (MMBaseModem  *modem,
                     GAsyncResult *res,
                     GTask        *task)
{
    MMBroadbandBearerMtkEccci      *self = g_task_get_source_object (task);
    PdnCheck                       *check = g_task_get_task_data (task);
    g_autoptr(MMMtkEccciPdnDetails) details = NULL;
    const gchar                    *response;
    GError                         *error = NULL;
    gboolean                        same;

    response = mm_base_modem_at_command_full_finish (modem, res, &error);
    if (!response) {
        g_prefix_error (&error, "couldn't read the APN of PDN %d: ", check->aid);
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    details = mm_mtk_eccci_pdn_details_new (response, (guint) check->aid);
    same = details->apn && !details->apn_differs && mm_mtk_eccci_apn_matches (check->apn, details->apn);
    if (!same)
        mm_obj_msg (self, "PDN id %d belongs to another PDN now", check->aid);
    g_task_return_int (task, same ? MM_BEARER_CONNECTION_STATUS_CONNECTED
                                  : MM_BEARER_CONNECTION_STATUS_DISCONNECTED);
    g_object_unref (task);
}

static void
pdn_check_active_ready (MMBaseModem  *modem,
                        GAsyncResult *res,
                        GTask        *task)
{
    PdnCheck       *check = g_task_get_task_data (task);
    MMPortSerialAt *primary;
    const gchar    *response;
    GError         *error = NULL;
    GList          *list = NULL;
    GList          *l;
    gboolean        active = FALSE;

    response = mm_base_modem_at_command_full_finish (modem, res, &error);
    if (response)
        list = mm_3gpp_parse_cgact_read_response (response, &error);
    if (error) {
        g_prefix_error (&error, "couldn't read the active PDNs: ");
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    for (l = list; l; l = g_list_next (l)) {
        MM3gppPdpContextActive *pdp = l->data;

        if (pdp->cid == (guint) check->aid) {
            active = pdp->active;
            break;
        }
    }
    mm_3gpp_pdp_context_active_list_free (list);

    primary = mm_base_modem_peek_port_primary (modem);
    if (active && check->apn && primary) {
        g_autofree gchar *cmd = g_strdup_printf ("+CGCONTRDP=%d", check->aid);

        mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (primary), cmd, 10, FALSE, FALSE, NULL,
                                       (GAsyncReadyCallback) pdn_check_apn_ready, task);
        return;
    }
    g_task_return_int (task, active ? MM_BEARER_CONNECTION_STATUS_CONNECTED
                                    : MM_BEARER_CONNECTION_STATUS_DISCONNECTED);
    g_object_unref (task);
}

static void
pdn_check (MMBroadbandBearerMtkEccci *self,
           GAsyncReadyCallback        callback,
           gpointer                   user_data)
{
    g_autoptr(MMBaseModem) modem = NULL;
    MMPortSerialAt        *primary = NULL;
    PdnCheck              *check;
    GTask                 *task;

    task = g_task_new (self, NULL, callback, user_data);
    if (self->priv->aid < 0) {
        /* no PDN of this bearer (not connected) */
        g_task_return_int (task, MM_BEARER_CONNECTION_STATUS_DISCONNECTED);
        g_object_unref (task);
        return;
    }
    g_object_get (self, MM_BASE_BEARER_MODEM, &modem, NULL);
    if (modem)
        primary = mm_base_modem_peek_port_primary (modem);
    if (!primary) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "primary port gone");
        g_object_unref (task);
        return;
    }
    check = g_new0 (PdnCheck, 1);
    check->aid = self->priv->aid;
    if (mm_broadband_modem_mtk_eccci_get_ims_used ())
        check->apn = g_strdup (self->priv->pdn_apn);
    g_task_set_task_data (task, check, (GDestroyNotify) pdn_check_free);
    mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (primary), "+CGACT?", 10,
                                   FALSE, FALSE, NULL,
                                   (GAsyncReadyCallback) pdn_check_active_ready, task);
}

static void
reported_down_check_ready (MMBroadbandBearerMtkEccci *self,
                           GAsyncResult              *res,
                           gpointer                   generation)
{
    MMBearerConnectionStatus status;

    status = pdn_check_finish (MM_BASE_BEARER (self), res, NULL);
    if (self->priv->generation != GPOINTER_TO_UINT (generation) ||
        mm_base_bearer_get_status (MM_BASE_BEARER (self)) != MM_BEARER_STATUS_CONNECTED)
        return;
    if (status == MM_BEARER_CONNECTION_STATUS_CONNECTED) {
        mm_obj_msg (self, "the report was about an earlier PDN with the id %d", self->priv->aid);
        return;
    }
    pdn_verified_down (self);
}

static void
report_connection_status (MMBaseBearer             *self,
                          MMBearerConnectionStatus  status,
                          const GError             *connection_error)
{
    MMBroadbandBearerMtkEccci *bearer = MM_BROADBAND_BEARER_MTK_ECCCI (self);

    /* strict: "+CGEV: ... PDN DEACT <aid>" can be late, and about another PDN */
    if (status == MM_BEARER_CONNECTION_STATUS_DISCONNECTED && mm_broadband_modem_mtk_eccci_get_ims_used () &&
        !bearer->priv->down_verified && bearer->priv->aid >= 0 &&
        mm_base_bearer_get_status (self) == MM_BEARER_STATUS_CONNECTED) {
        pdn_check (bearer, (GAsyncReadyCallback) reported_down_check_ready,
                   GUINT_TO_POINTER (bearer->priv->generation));
        return;
    }

    if (status == MM_BEARER_CONNECTION_STATUS_DISCONNECTED) {
        clear_netdev (&bearer->priv->netdev);
        /* deactivated by the network: the AP side of the interface goes down too */
        if (bearer->priv->eif_id >= 0) {
            g_autoptr(MMBaseModem) modem = NULL;

            g_object_get (self, MM_BASE_BEARER_MODEM, &modem, NULL);
            if (modem)
                eif_down (modem, mm_base_modem_peek_port_primary (modem), bearer->priv->eif_id);
        }
        bearer->priv->aid = -1;
        bearer->priv->eif_id = -1;
        g_clear_pointer (&bearer->priv->apn, g_free);
    }
    MM_BASE_BEARER_CLASS (mm_broadband_bearer_mtk_eccci_parent_class)->report_connection_status (self, status, connection_error);
}

/* Returns whether the interface is the one of this bearer */
gboolean
mm_broadband_bearer_mtk_eccci_eif_ifdown (MMBroadbandBearerMtkEccci *self,
                                          gint                       eif_id)
{
    if (eif_id < 0)
        return FALSE;
    /* the bearer deactivated that PDN and confirms the interface itself */
    if (eif_id == self->priv->released_eif_id)
        return TRUE;
    /* strict: the PDN went down while it was set up, connect_step() ends the attempt */
    if (eif_id == self->priv->pending_eif_id) {
        self->priv->pending_down = TRUE;
        return TRUE;
    }
    if (self->priv->eif_id != eif_id)
        return FALSE;
    if (mm_base_bearer_get_status (MM_BASE_BEARER (self)) != MM_BEARER_STATUS_CONNECTED) {
        if (mm_broadband_modem_mtk_eccci_get_ims_used () &&
            mm_base_bearer_get_status (MM_BASE_BEARER (self)) == MM_BEARER_STATUS_CONNECTING)
            self->priv->pending_down = TRUE;
        return TRUE;
    }
    mm_obj_msg (self, "PDN %d: the modem took interface %d down", self->priv->aid, eif_id);
    pdn_verified_down (self);
    return TRUE;
}

#if defined WITH_SUSPEND_RESUME
/* After a resume: is the PDN of the bearer still active? */

static void
reload_ready (MMBroadbandBearerMtkEccci *self,
              GAsyncResult              *res,
              GTask                     *task)
{
    GError                   *error = NULL;
    MMBearerConnectionStatus  status;
    gint                      aid = GPOINTER_TO_INT (g_task_get_task_data (task));

    status = pdn_check_finish (MM_BASE_BEARER (self), res, &error);
    if (error)
        g_task_return_error (task, error);
    else {
        if (status == MM_BEARER_CONNECTION_STATUS_DISCONNECTED && aid >= 0) {
            mm_obj_msg (self, "PDN %d is no longer active after the resume", aid);
            if (self->priv->aid == aid)
                self->priv->down_verified = TRUE;
        }
        g_task_return_int (task, status);
    }
    g_object_unref (task);
}

static void
reload_connection_status (MMBaseBearer        *_self,
                          GAsyncReadyCallback  callback,
                          gpointer             user_data)
{
    MMBroadbandBearerMtkEccci *self = MM_BROADBAND_BEARER_MTK_ECCCI (_self);
    GTask                     *task = g_task_new (self, NULL, callback, user_data);

    g_task_set_task_data (task, GINT_TO_POINTER (self->priv->aid), NULL);
    pdn_check (self, (GAsyncReadyCallback) reload_ready, task);
}
#endif

MMBaseBearer *
mm_broadband_bearer_mtk_eccci_new_finish (GAsyncResult  *res,
                                          GError       **error)
{
    g_autoptr(GObject) source = NULL;
    GObject           *bearer;

    source = g_async_result_get_source_object (res);
    bearer = g_async_initable_new_finish (G_ASYNC_INITABLE (source), res, error);
    if (!bearer)
        return NULL;
    MM_BROADBAND_BEARER_MTK_ECCCI (bearer)->priv->ims =
        mm_base_bearer_get_apn_type (MM_BASE_BEARER (bearer)) == MM_BEARER_APN_TYPE_IMS;

    /* Only export valid bearers */
    mm_base_bearer_export (MM_BASE_BEARER (bearer));
    return MM_BASE_BEARER (bearer);
}

void
mm_broadband_bearer_mtk_eccci_new (MMBroadbandModem    *modem,
                                   MMBearerProperties  *config,
                                   GCancellable        *cancellable,
                                   GAsyncReadyCallback  callback,
                                   gpointer             user_data)
{
    g_async_initable_new_async (MM_TYPE_BROADBAND_BEARER_MTK_ECCCI,
                                G_PRIORITY_DEFAULT,
                                cancellable,
                                callback,
                                user_data,
                                MM_BASE_BEARER_MODEM, modem,
#if MM_CHECK_VERSION (1, 25, 0)
                                MM_BIND_TO, modem,
#endif
                                MM_BASE_BEARER_CONFIG, config,
                                NULL);
}

static void
mm_broadband_bearer_mtk_eccci_init (MMBroadbandBearerMtkEccci *self)
{
    self->priv = mm_broadband_bearer_mtk_eccci_get_instance_private (self);
    self->priv->aid = -1;
    self->priv->eif_id = -1;
    self->priv->released_eif_id = -1;
    self->priv->pending_eif_id = -1;
    /* before any handler of others */
    g_signal_connect (self, "notify::" MM_BASE_BEARER_STATUS, G_CALLBACK (status_changed), NULL);
}

static void
finalize (GObject *object)
{
    MMBroadbandBearerMtkEccci *self = MM_BROADBAND_BEARER_MTK_ECCCI (object);

    clear_netdev (&self->priv->netdev);
    g_clear_pointer (&self->priv->candidates, g_ptr_array_unref);
    g_free (self->priv->apn);
    g_free (self->priv->pdn_apn);
    g_clear_pointer (&self->priv->pcscf4, g_ptr_array_unref);
    g_clear_pointer (&self->priv->pcscf6, g_ptr_array_unref);
    G_OBJECT_CLASS (mm_broadband_bearer_mtk_eccci_parent_class)->finalize (object);
}

static void
mm_broadband_bearer_mtk_eccci_class_init (MMBroadbandBearerMtkEccciClass *klass)
{
    MMBaseBearerClass      *base_bearer_class = MM_BASE_BEARER_CLASS (klass);
    MMBroadbandBearerClass *broadband_bearer_class = MM_BROADBAND_BEARER_CLASS (klass);

    G_OBJECT_CLASS (klass)->finalize = finalize;
    base_bearer_class->report_connection_status = report_connection_status;

    /* No periodic +CGACT? polling: disconnections come as +EIF ifdown and
     * +CGEV PDN DEACT; only the resume checks the PDN */
    base_bearer_class->load_connection_status = NULL;
    base_bearer_class->load_connection_status_finish = NULL;
#if defined WITH_SUSPEND_RESUME
    base_bearer_class->reload_connection_status = reload_connection_status;
    base_bearer_class->reload_connection_status_finish = pdn_check_finish;
#endif

    /* the whole sequence: no profile selection, so no +CGDCONT writes */
    broadband_bearer_class->connect_3gpp = connect_3gpp;
    broadband_bearer_class->connect_3gpp_finish = connect_3gpp_finish;
    broadband_bearer_class->disconnect_3gpp = disconnect_3gpp;
    broadband_bearer_class->disconnect_3gpp_finish = disconnect_3gpp_finish;
}
