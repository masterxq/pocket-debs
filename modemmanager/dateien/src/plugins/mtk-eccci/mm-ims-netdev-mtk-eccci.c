/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ModemManager leaves the net devices of its bearers to its client. A bearer
 * for IMS has none that would do it: NetworkManager must not touch the device
 * (it would become a way to the internet, with routes and DNS servers), and
 * the IMS service gets a session only once there is an address. The device
 * belongs to the bearer and goes with it, so it is set up here, in two parts:
 *
 *   - The bearer itself makes the device safe (new()), until the PDN is gone
 *     but the modem cannot give the device to another one yet (free()). With
 *     the settings of the kernel a device that is up would get a default
 *     route from the first router advertisement, and one that is preferred to
 *     the route to the internet. Which device it will be is only known after
 *     the activation, so this is done for all that are free before it, and
 *     the others are given back then. It holds for every bearer for IMS,
 *     whoever asked for it, and whoever else sets the device up.
 *   - Addresses, and up: start() and stop(), for the IMS service only.
 *
 * IPv6: the kernel does SLAAC. The link-local address is the one the modem
 * reported, the network expects that; the identifier in the global one is up
 * to the phone, it has the /64 for itself (3GPP TS 23.401, 5.3.1.2.2). Of a
 * router advertisement only the prefix is taken: no default route, no other
 * routes. The route to the P-CSCF is up to the IMS service.
 *
 * The answers of the kernel to requests of rtnetlink are there when sendto()
 * returns, so requests are synchronous.
 */

#include <config.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_addr.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <glib-unix.h>

#include <ModemManager.h>
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-ims-netdev-mtk-eccci.h"

#define SYSCTL_IPV6 "/proc/sys/net/ipv6/conf/%s/%s"

static const struct {
    const gchar *name;
    const gchar *value;
    gboolean     optional; /* depends on the configuration of the kernel */
} settings[] = {
    { "disable_ipv6",               "0", FALSE },
    { "addr_gen_mode",              "1", FALSE }, /* no link-local address of the kernel's own */
    { "accept_ra",                  "2", FALSE }, /* also while the phone shares its connection (forwarding) */
    { "accept_ra_defrtr",           "0", FALSE },
    { "accept_ra_pinfo",            "1", FALSE },
    { "accept_ra_rt_info_max_plen", "0", TRUE },
    { "autoconf",                   "1", FALSE },
    { "use_tempaddr",               "0", FALSE },
};

struct _MMImsNetdevMtkEccci {
    gchar    *name;
    guint     refs;
    gboolean  given_back;
    guint     ifindex;
    gint      family;
    gint      fd;      /* requests */
    gint      events;
    guint     events_id;
    guint     seq;
    guint     old_mtu; /* 0: not known */
    gchar    *old_settings[G_N_ELEMENTS (settings)];

    MMImsNetdevMtkEccciChanged changed;
    gpointer                   user_data;
};

typedef struct {
    struct nlmsghdr h;
    union {
        struct ifinfomsg link;
        struct ifaddrmsg address;
    };
    guint8 attributes[128];
} Request;

static GList *devices; /* not given back */

static MMImsNetdevMtkEccci *
find_device (const gchar *name)
{
    GList *l;

    for (l = devices; l; l = g_list_next (l))
        if (g_str_equal (((MMImsNetdevMtkEccci *) l->data)->name, name))
            return l->data;
    return NULL;
}

/*****************************************************************************/
/* rtnetlink */

static void
request_init (Request *req,
              guint16  type,
              guint16  flags,
              gsize    len)
{
    memset (req, 0, sizeof (*req));
    req->h.nlmsg_type = type;
    req->h.nlmsg_flags = NLM_F_REQUEST | flags;
    req->h.nlmsg_len = NLMSG_LENGTH (len);
}

static void
request_add (Request      *req,
             guint16       type,
             gconstpointer data,
             gsize         len)
{
    struct rtattr *rta;

    g_assert (NLMSG_ALIGN (req->h.nlmsg_len) + RTA_SPACE (len) <= sizeof (*req));
    rta = (struct rtattr *) (gpointer) ((guint8 *) req + NLMSG_ALIGN (req->h.nlmsg_len));
    rta->rta_type = type;
    rta->rta_len = RTA_LENGTH (len);
    memcpy (RTA_DATA (rta), data, len);
    req->h.nlmsg_len = NLMSG_ALIGN (req->h.nlmsg_len) + RTA_SPACE (len);
}

typedef void (* MessageFn) (MMImsNetdevMtkEccci *self,
                            struct nlmsghdr     *h,
                            gpointer             user_data);

/* Returns 0 or an errno */
static gint
request_run (MMImsNetdevMtkEccci *self,
             Request             *req,
             MessageFn            fn,
             gpointer             user_data)
{
    guint8 buf[32768] __attribute__ ((aligned (NLMSG_ALIGNTO)));

    req->h.nlmsg_seq = ++self->seq;
    if (send (self->fd, req, req->h.nlmsg_len, 0) < 0)
        return errno;
    for (;;) {
        struct nlmsghdr *h;
        gssize           received = recv (self->fd, buf, sizeof (buf), 0);
        guint            n;

        if (received < 0 && errno == EINTR)
            continue;
        if (received <= 0)
            return received ? errno : EIO;
        n = (guint) received;
        for (h = (struct nlmsghdr *) (gpointer) buf; NLMSG_OK (h, n); h = NLMSG_NEXT (h, n)) {
            if (h->nlmsg_seq != self->seq)
                continue;
            if (h->nlmsg_type == NLMSG_ERROR)
                return -((struct nlmsgerr *) NLMSG_DATA (h))->error;
            if (h->nlmsg_type == NLMSG_DONE)
                return 0;
            if (fn)
                fn (self, h, user_data);
        }
    }
}

static gint
set_link (MMImsNetdevMtkEccci *self,
          gboolean             up,
          guint32              mtu) /* 0: as it is */
{
    Request req;

    request_init (&req, RTM_NEWLINK, NLM_F_ACK, sizeof (req.link));
    req.link.ifi_index = (gint) self->ifindex;
    req.link.ifi_change = IFF_UP;
    req.link.ifi_flags = up ? IFF_UP : 0;
    if (mtu)
        request_add (&req, IFLA_MTU, &mtu, sizeof (mtu));
    return request_run (self, &req, NULL, NULL);
}

static gint
change_address (MMImsNetdevMtkEccci *self,
                gboolean             add,
                gint                 family,
                gconstpointer        address,
                guint8               prefix)
{
    gsize   len = (family == AF_INET6) ? sizeof (struct in6_addr) : sizeof (struct in_addr);
    Request req;

    request_init (&req, add ? RTM_NEWADDR : RTM_DELADDR, NLM_F_ACK | (add ? NLM_F_CREATE | NLM_F_REPLACE : 0),
                  sizeof (req.address));
    req.address.ifa_family = (guint8) family;
    req.address.ifa_prefixlen = prefix;
    req.address.ifa_index = self->ifindex;
    req.address.ifa_scope = (family == AF_INET6) ? RT_SCOPE_LINK : RT_SCOPE_UNIVERSE;
    if (family == AF_INET6)
        req.address.ifa_flags = IFA_F_NODAD; /* nobody else is on the link */
    request_add (&req, IFA_LOCAL, address, len);
    request_add (&req, IFA_ADDRESS, address, len);
    return request_run (self, &req, NULL, NULL);
}

/*****************************************************************************/
/* Addresses on the device */

typedef struct {
    gint    family;
    guint8  prefix;
    guint8  scope;
    guint32 flags;
    guint32 valid; /* seconds */
    guint8  address[sizeof (struct in6_addr)];
} Address;

static void
address_received (MMImsNetdevMtkEccci *self,
                  struct nlmsghdr     *h,
                  GArray              *list)
{
    struct ifaddrmsg *ifa = NLMSG_DATA (h);
    struct rtattr    *rta = IFA_RTA (ifa);
    guint             n = (guint) IFA_PAYLOAD (h);
    gboolean          has_local = FALSE;
    Address           a = { 0 };
    gsize             len;

    if (h->nlmsg_type != RTM_NEWADDR || ifa->ifa_index != self->ifindex ||
        (ifa->ifa_family != AF_INET && ifa->ifa_family != AF_INET6))
        return;
    a.family = ifa->ifa_family;
    a.prefix = ifa->ifa_prefixlen;
    a.scope = ifa->ifa_scope;
    a.flags = ifa->ifa_flags;
    a.valid = G_MAXUINT32;
    len = (a.family == AF_INET6) ? sizeof (struct in6_addr) : sizeof (struct in_addr);
    for (; RTA_OK (rta, n); rta = RTA_NEXT (rta, n)) {
        if ((rta->rta_type == IFA_LOCAL || (rta->rta_type == IFA_ADDRESS && !has_local)) && RTA_PAYLOAD (rta) == len) {
            memcpy (a.address, RTA_DATA (rta), len);
            has_local = (rta->rta_type == IFA_LOCAL);
        } else if (rta->rta_type == IFA_FLAGS && RTA_PAYLOAD (rta) == sizeof (guint32))
            memcpy (&a.flags, RTA_DATA (rta), sizeof (guint32));
        else if (rta->rta_type == IFA_CACHEINFO && RTA_PAYLOAD (rta) >= sizeof (struct ifa_cacheinfo))
            a.valid = ((struct ifa_cacheinfo *) RTA_DATA (rta))->ifa_valid;
    }
    g_array_append_val (list, a);
}

static GArray *
load_addresses (MMImsNetdevMtkEccci *self,
                gint                 family) /* AF_UNSPEC: all */
{
    GArray  *list = g_array_new (FALSE, FALSE, sizeof (Address));
    Request  req;

    request_init (&req, RTM_GETADDR, NLM_F_DUMP, sizeof (req.address));
    req.address.ifa_family = (guint8) family;
    request_run (self, &req, (MessageFn) address_received, list);
    return list;
}

gchar *
mm_ims_netdev_mtk_eccci_get_address (MMImsNetdevMtkEccci *self,
                                     const gchar         *address)
{
    g_autoptr(GArray)  list = load_addresses (self, self->family);
    const Address     *found = NULL;
    gchar              text[INET6_ADDRSTRLEN];
    guint8             wanted[sizeof (struct in6_addr)];
    guint              i;

    if (address && inet_pton (self->family, address, wanted) != 1)
        return NULL;
    for (i = 0; i < list->len; i++) {
        const Address *a = &g_array_index (list, Address, i);

        if (a->scope != RT_SCOPE_UNIVERSE || !a->valid || (a->flags & (IFA_F_TENTATIVE | IFA_F_DADFAILED)))
            continue;
        if (address && memcmp (a->address, wanted, (self->family == AF_INET6) ? 16 : 4) != 0)
            continue;
        if (!found || ((found->flags & IFA_F_DEPRECATED) && !(a->flags & IFA_F_DEPRECATED)))
            found = a;
    }
    return found ? g_strdup (inet_ntop (self->family, found->address, text, sizeof (text))) : NULL;
}

static gboolean
events_cb (gint          fd,
           GIOCondition  condition,
           gpointer      user_data)
{
    MMImsNetdevMtkEccci *self = user_data;
    guint8               buf[8192] __attribute__ ((aligned (NLMSG_ALIGNTO)));
    gboolean             mine = FALSE;
    gssize               received;

    while ((received = recv (fd, buf, sizeof (buf), MSG_DONTWAIT)) != 0) {
        struct nlmsghdr *h;
        guint            n;

        if (received < 0) {
            if (errno == EINTR)
                continue;
            /* events were lost: look */
            if (errno == ENOBUFS) {
                mine = TRUE;
                continue;
            }
            break;
        }
        n = (guint) received;
        for (h = (struct nlmsghdr *) (gpointer) buf; NLMSG_OK (h, n); h = NLMSG_NEXT (h, n)) {
            if (h->nlmsg_type == RTM_NEWADDR || h->nlmsg_type == RTM_DELADDR)
                mine |= ((struct ifaddrmsg *) NLMSG_DATA (h))->ifa_index == self->ifindex;
        }
    }
    /* may end with mm_ims_netdev_mtk_eccci_free() */
    if (mine)
        self->changed (self, self->user_data);
    return G_SOURCE_CONTINUE;
}

/*****************************************************************************/
/* Settings */

static gchar *
setting_read (const gchar *path)
{
    gchar *value = NULL;

    if (!g_file_get_contents (path, &value, NULL, NULL))
        return NULL;
    return g_strstrip (value);
}

static gboolean
setting_write (const gchar *path,
               const gchar *value)
{
    gint     fd = open (path, O_WRONLY | O_CLOEXEC);
    gboolean ok;

    if (fd < 0)
        return FALSE;
    ok = write (fd, value, strlen (value)) == (gssize) strlen (value);
    close (fd);
    return ok;
}

static gboolean
apply_settings (MMImsNetdevMtkEccci  *self,
                GError              **error)
{
    guint i;

    for (i = 0; i < G_N_ELEMENTS (settings); i++) {
        g_autofree gchar *path = g_strdup_printf (SYSCTL_IPV6, self->name, settings[i].name);

        self->old_settings[i] = setting_read (path);
        if (!setting_write (path, settings[i].value) && !settings[i].optional) {
            g_set_error (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "%s of %s cannot be set: %s",
                         settings[i].name, self->name, g_strerror (errno));
            return FALSE;
        }
    }
    return TRUE;
}

static void
restore_settings (MMImsNetdevMtkEccci *self)
{
    guint i;

    for (i = G_N_ELEMENTS (settings); i-- > 0;) {
        g_autofree gchar *path = g_strdup_printf (SYSCTL_IPV6, self->name, settings[i].name);

        /* left by a ModemManager that crashed: what the kernel gives a new device */
        if (g_strcmp0 (self->old_settings[i], settings[i].value) == 0 && !g_str_equal (settings[i].name, "disable_ipv6")) {
            g_autofree gchar *initial = g_strdup_printf (SYSCTL_IPV6, "default", settings[i].name);

            g_free (self->old_settings[i]);
            self->old_settings[i] = setting_read (initial);
        }
        if (self->old_settings[i])
            setting_write (path, self->old_settings[i]);
        g_clear_pointer (&self->old_settings[i], g_free);
    }
}

/*****************************************************************************/

static void
remove_addresses (MMImsNetdevMtkEccci *self)
{
    g_autoptr(GArray) list = load_addresses (self, AF_UNSPEC);
    guint             i;

    for (i = 0; i < list->len; i++) {
        const Address *a = &g_array_index (list, Address, i);

        change_address (self, FALSE, a->family, a->address, a->prefix);
    }
}

static gboolean
is_there (MMImsNetdevMtkEccci *self)
{
    /* another device can have the name by now, but not the index */
    return self->ifindex && self->fd >= 0 && if_nametoindex (self->name) == self->ifindex;
}

void
mm_ims_netdev_mtk_eccci_stop (MMImsNetdevMtkEccci *self)
{
    if (self->events_id) {
        g_source_remove (self->events_id);
        self->events_id = 0;
    }
    if (self->given_back || !is_there (self))
        return;
    set_link (self, FALSE, self->old_mtu);
    /* IPv4 ones stay otherwise */
    remove_addresses (self);
}

static void
give_back (MMImsNetdevMtkEccci *self)
{
    if (self->given_back)
        return;
    mm_ims_netdev_mtk_eccci_stop (self);
    self->given_back = TRUE;
    devices = g_list_remove (devices, self);
    if (!is_there (self))
        return;
    restore_settings (self);
    /* addr_gen_mode gives the device a link-local address at once, also while it is down */
    remove_addresses (self);
}

void
mm_ims_netdev_mtk_eccci_give_back (const gchar *name)
{
    MMImsNetdevMtkEccci *self = find_device (name);

    if (self)
        give_back (self);
}

void
mm_ims_netdev_mtk_eccci_free (MMImsNetdevMtkEccci *self)
{
    guint i;

    if (--self->refs)
        return;
    give_back (self);
    if (self->events >= 0)
        close (self->events);
    if (self->fd >= 0)
        close (self->fd);
    for (i = 0; i < G_N_ELEMENTS (settings); i++)
        g_free (self->old_settings[i]);
    g_free (self->name);
    g_free (self);
}

static gint
open_socket (guint32 groups)
{
    struct sockaddr_nl addr = { .nl_family = AF_NETLINK, .nl_groups = groups };
    struct timeval     limit = { .tv_sec = 2 };
    gint               fd;

    fd = socket (AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd >= 0 &&
        (bind (fd, (struct sockaddr *) &addr, sizeof (addr)) < 0 ||
         setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit)) < 0)) {
        close (fd);
        return -1;
    }
    return fd;
}

MMImsNetdevMtkEccci *
mm_ims_netdev_mtk_eccci_new (const gchar  *name,
                             GError      **error)
{
    MMImsNetdevMtkEccci *self = find_device (name);
    g_autofree gchar    *mtu_path = g_strdup_printf ("/sys/class/net/%s/mtu", name);
    g_autofree gchar    *old_mtu = setting_read (mtu_path);
    gint                 result = 0;

    /* two bearers at the same time */
    if (self) {
        self->refs++;
        return self;
    }
    self = g_new0 (MMImsNetdevMtkEccci, 1);
    self->refs = 1;
    self->name = g_strdup (name);
    self->old_mtu = old_mtu ? (guint) g_ascii_strtoull (old_mtu, NULL, 10) : 0;
    self->ifindex = if_nametoindex (name);
    self->fd = open_socket (0);
    self->events = open_socket (RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR);
    devices = g_list_prepend (devices, self);
    if (!self->ifindex) {
        g_set_error (error, MM_CORE_ERROR, MM_CORE_ERROR_NOT_FOUND, "no net device %s", name);
        mm_ims_netdev_mtk_eccci_free (self);
        return NULL;
    }
    /* down first: whoever had the device before may have left something */
    if (self->fd < 0 || self->events < 0 || (result = set_link (self, FALSE, 0))) {
        g_set_error (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "net device %s cannot be set up: %s", name,
                     result ? g_strerror (result) : "no rtnetlink");
        mm_ims_netdev_mtk_eccci_free (self);
        return NULL;
    }
    remove_addresses (self);
    if (!apply_settings (self, error)) {
        mm_ims_netdev_mtk_eccci_free (self);
        return NULL;
    }
    return self;
}

gboolean
mm_ims_netdev_mtk_eccci_start (MMImsNetdevMtkEccci         *self,
                               const gchar                 *ipv4,
                               const gchar                 *ipv6,
                               guint                        mtu,
                               MMImsNetdevMtkEccciChanged   changed,
                               gpointer                     user_data,
                               GError                     **error)
{
    guint8       address[sizeof (struct in6_addr)];
    const gchar *step = "address";
    gint         result = EINVAL;

    if (self->given_back) {
        g_set_error (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "net device %s is used by another bearer", self->name);
        return FALSE;
    }
    self->family = ipv6 ? AF_INET6 : AF_INET;
    self->changed = changed;
    self->user_data = user_data;
    if (inet_pton (self->family, ipv6 ? ipv6 : ipv4, address) != 1)
        goto failed;
    /* also if someone else has set it up meanwhile: router advertisements count from here on */
    step = "down";
    if ((result = set_link (self, FALSE, 0)))
        goto failed;
    step = "up";
    if ((result = set_link (self, TRUE, mtu)))
        goto failed;
    step = "address";
    if ((result = change_address (self, TRUE, self->family, address, ipv6 ? 64 : 32)))
        goto failed;
    self->events_id = g_unix_fd_add (self->events, G_IO_IN, events_cb, self);
    return TRUE;

failed:
    g_set_error (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "net device %s: %s: %s", self->name, step, g_strerror (result));
    mm_ims_netdev_mtk_eccci_stop (self);
    return FALSE;
}
