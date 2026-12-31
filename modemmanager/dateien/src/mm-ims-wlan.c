/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The kernel reports changes of links and routes (rtnetlink). The level is
 * asked for (nl80211) every POLL s while there is a WLAN: a threshold in the
 * driver (CQM) belongs to the supplicant, which roams by it. Neither wakes the
 * phone.
 */

#include <config.h>

#include <errno.h>
#include <net/if.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <linux/rtnetlink.h>

#include <glib-unix.h>

#include "mm-context.h"
#include "mm-ims-wlan.h"
#include "mm-log-object.h"

#define POLL      10  /* seconds */
#define POLL_TEST 100 /* ms */
#define SETTLE    300 /* ms: the reports of one change come in a row */

struct _MMImsWlan {
    gpointer   log_object; /* not a reference */
    void    (* changed) (gpointer user_data);
    gpointer   user_data;

    gint       route_fd;
    guint      route_id;
    guint      settle_id;
    gint       level_fd;
    guint      level_id;
    guint      poll_id;
    guint16    family; /* of nl80211, 0: not known yet */

    gchar     *dev;    /* NULL: none */
    gint       rssi;
};

/*****************************************************************************/
/* Level */

typedef struct {
    struct nlmsghdr   n;
    struct genlmsghdr g;
    gchar             attributes[64];
} Request;

static void
request (MMImsWlan   *self,
         guint16      type,
         guint8       cmd,
         guint16      flags,
         guint16      attribute,
         const void  *data,
         gsize        len)
{
    Request        r = { 0 };
    struct nlattr *a = (struct nlattr *) r.attributes;

    a->nla_type = attribute;
    a->nla_len = (guint16) (NLA_HDRLEN + len);
    memcpy (r.attributes + NLA_HDRLEN, data, len);
    r.n.nlmsg_type = type;
    r.n.nlmsg_flags = NLM_F_REQUEST | flags;
    r.n.nlmsg_len = (guint32) (NLMSG_LENGTH (GENL_HDRLEN) + NLA_ALIGN (a->nla_len));
    r.g.cmd = cmd;
    r.g.version = 1;
    if (send (self->level_fd, &r, r.n.nlmsg_len, 0) < 0)
        mm_obj_dbg (self->log_object, "level of the WLAN not asked for: %s", g_strerror (errno));
}

static const struct nlattr *
find_attribute (const void *data,
                gsize       len,
                guint16     type)
{
    const guint8 *p = data;

    while (len >= NLA_HDRLEN) {
        const struct nlattr *a = (const struct nlattr *) p;
        gsize                step = NLA_ALIGN (a->nla_len);

        if (a->nla_len < NLA_HDRLEN || a->nla_len > len)
            break;
        if ((a->nla_type & NLA_TYPE_MASK) == type)
            return a;
        if (step >= len)
            break;
        p += step;
        len -= step;
    }
    return NULL;
}

#define ATTRIBUTE_DATA(a) ((const guint8 *) (a) + NLA_HDRLEN)
#define ATTRIBUTE_LEN(a)  ((gsize) (a)->nla_len - NLA_HDRLEN)

static void
ask_level (MMImsWlan *self)
{
    guint32 ifindex;

    if (self->level_fd < 0 || !self->dev)
        return;
    if (!self->family) {
        request (self, GENL_ID_CTRL, CTRL_CMD_GETFAMILY, 0, CTRL_ATTR_FAMILY_NAME, NL80211_GENL_NAME,
                 sizeof (NL80211_GENL_NAME));
        return;
    }
    /* as a client the only station is the access point */
    if ((ifindex = if_nametoindex (self->dev)))
        request (self, self->family, NL80211_CMD_GET_STATION, NLM_F_DUMP, NL80211_ATTR_IFINDEX, &ifindex, sizeof (ifindex));
}

static gboolean
level_cb (gint          fd,
          GIOCondition  condition,
          gpointer      user_data)
{
    MMImsWlan *self = user_data;
    union {
        struct nlmsghdr n;
        gchar           bytes[16384];
    } buf;
    gboolean   news = FALSE;
    gssize     got;

    while ((got = recv (fd, &buf, sizeof (buf), MSG_DONTWAIT)) > 0) {
        const struct nlmsghdr *n = &buf.n;
        guint                  left = (guint) got;

        for (; NLMSG_OK (n, left); n = NLMSG_NEXT (n, left)) {
            const struct nlattr *a;
            const guint8        *attributes;
            gsize                len;

            if (n->nlmsg_type < NLMSG_MIN_TYPE || n->nlmsg_len < NLMSG_LENGTH (GENL_HDRLEN))
                continue;
            attributes = (const guint8 *) NLMSG_DATA (n) + GENL_HDRLEN;
            len = n->nlmsg_len - NLMSG_LENGTH (GENL_HDRLEN);
            if (n->nlmsg_type == GENL_ID_CTRL) {
                a = find_attribute (attributes, len, CTRL_ATTR_FAMILY_ID);
                if (!self->family && a && ATTRIBUTE_LEN (a) >= sizeof (guint16)) {
                    memcpy (&self->family, ATTRIBUTE_DATA (a), sizeof (guint16));
                    ask_level (self);
                }
                continue;
            }
            a = find_attribute (attributes, len, NL80211_ATTR_STA_INFO);
            if (a)
                a = find_attribute (ATTRIBUTE_DATA (a), ATTRIBUTE_LEN (a), NL80211_STA_INFO_SIGNAL);
            if (a && ATTRIBUTE_LEN (a) >= 1 && self->dev) {
                self->rssi = (gint8) *ATTRIBUTE_DATA (a);
                news = TRUE;
            }
        }
    }
    if (news)
        self->changed (self->user_data);
    return G_SOURCE_CONTINUE;
}

/*****************************************************************************/
/* Way out */

static gboolean
is_wlan (const gchar *dev)
{
    g_autofree gchar *path = g_strdup_printf ("/sys/class/net/%s/phy80211", dev);

    return g_file_test (path, G_FILE_TEST_EXISTS);
}

/* The WLAN device with a default route, NULL: none */
static gchar *
find_device (void)
{
    static const struct {
        const gchar *file;
        guint        fields;
        guint        dev;
        guint        address;
        guint        length;
        const gchar *no_length;
    } tables[] = {
        { "/proc/net/route",      8,  0, 1, 7, "00000000" },
        { "/proc/net/ipv6_route", 10, 9, 0, 1, "00" },
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (tables); i++) {
        g_autofree gchar  *text = NULL;
        g_auto(GStrv)      lines = NULL;
        guint              l;

        if (!g_file_get_contents (tables[i].file, &text, NULL, NULL))
            continue;
        lines = g_strsplit (text, "\n", -1);
        for (l = 0; lines[l]; l++) {
            g_autoptr(GPtrArray) f = g_ptr_array_new ();
            gchar               *save = NULL;
            gchar               *word;

            for (word = strtok_r (lines[l], " \t", &save); word; word = strtok_r (NULL, " \t", &save))
                g_ptr_array_add (f, word);
            if (f->len < tables[i].fields ||
                !g_str_equal (g_ptr_array_index (f, tables[i].length), tables[i].no_length) ||
                strspn (g_ptr_array_index (f, tables[i].address), "0") != strlen (g_ptr_array_index (f, tables[i].address)) ||
                !is_wlan (g_ptr_array_index (f, tables[i].dev)))
                continue;
            return g_strdup (g_ptr_array_index (f, tables[i].dev));
        }
    }
    return NULL;
}

/* For the tests: the file "wlan" with the level, no file: no WLAN */
static void
look_at_file (MMImsWlan *self)
{
    g_autofree gchar *path = g_build_filename (mm_context_get_test_ims_root (), "wlan", NULL);
    g_autofree gchar *text = NULL;

    g_clear_pointer (&self->dev, g_free);
    if (g_file_get_contents (path, &text, NULL, NULL)) {
        self->dev = g_strdup ("test");
        self->rssi = atoi (text);
    }
}

static gboolean
poll_cb (MMImsWlan *self)
{
    if (mm_context_get_test_ims_root ()) {
        look_at_file (self);
        self->changed (self->user_data);
    } else
        ask_level (self);
    return G_SOURCE_CONTINUE;
}

static void
look (MMImsWlan *self)
{
    g_autofree gchar *dev = find_device ();

    if (g_strcmp0 (dev, self->dev) == 0)
        return;
    g_free (self->dev);
    self->dev = g_steal_pointer (&dev);
    self->rssi = 0;
    if (self->poll_id) {
        g_source_remove (self->poll_id);
        self->poll_id = 0;
    }
    if (self->dev) {
        self->poll_id = g_timeout_add_seconds (POLL, (GSourceFunc) poll_cb, self);
        ask_level (self);
    }
    self->changed (self->user_data);
}

static gboolean
settle_cb (MMImsWlan *self)
{
    self->settle_id = 0;
    look (self);
    return G_SOURCE_REMOVE;
}

static gboolean
route_cb (gint          fd,
          GIOCondition  condition,
          gpointer      user_data)
{
    MMImsWlan *self = user_data;
    gchar      buf[8192];

    /* not read: what there is now is looked up; an overrun (ENOBUFS) is a change, too */
    while (recv (fd, buf, sizeof (buf), MSG_DONTWAIT) > 0);
    if (!self->settle_id)
        self->settle_id = g_timeout_add (SETTLE, (GSourceFunc) settle_cb, self);
    return G_SOURCE_CONTINUE;
}

/*****************************************************************************/

gboolean
mm_ims_wlan_is_there (MMImsWlan *self)
{
    return !!self->dev;
}

gint
mm_ims_wlan_get_rssi (MMImsWlan *self)
{
    return self->dev ? self->rssi : 0;
}

static gint
open_netlink (gint    protocol,
              guint32 groups)
{
    struct sockaddr_nl address = { .nl_family = AF_NETLINK, .nl_groups = groups };
    gint               fd = socket (AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, protocol);

    if (fd >= 0 && bind (fd, (struct sockaddr *) &address, sizeof (address)) < 0) {
        close (fd);
        fd = -1;
    }
    return fd;
}

MMImsWlan *
mm_ims_wlan_new (gpointer    log_object,
                 void     (* changed) (gpointer user_data),
                 gpointer    user_data)
{
    MMImsWlan *self = g_new0 (MMImsWlan, 1);

    self->log_object = log_object;
    self->changed = changed;
    self->user_data = user_data;
    self->route_fd = -1;
    self->level_fd = -1;
    if (mm_context_get_test_ims_root ()) {
        look_at_file (self);
        self->poll_id = g_timeout_add (POLL_TEST, (GSourceFunc) poll_cb, self);
        return self;
    }
    self->route_fd = open_netlink (NETLINK_ROUTE, RTMGRP_LINK | RTMGRP_IPV4_ROUTE | RTMGRP_IPV6_ROUTE);
    self->level_fd = open_netlink (NETLINK_GENERIC, 0);
    if (self->route_fd < 0 || self->level_fd < 0)
        mm_obj_warn (log_object, "the kernel does not tell about the WLAN: %s", g_strerror (errno));
    if (self->route_fd >= 0)
        self->route_id = g_unix_fd_add (self->route_fd, G_IO_IN | G_IO_ERR, route_cb, self);
    if (self->level_fd >= 0)
        self->level_id = g_unix_fd_add (self->level_fd, G_IO_IN | G_IO_ERR, level_cb, self);
    /* the caller does not have the object yet */
    self->settle_id = g_idle_add ((GSourceFunc) settle_cb, self);
    return self;
}

static void
clear_source (guint *id)
{
    if (*id)
        g_source_remove (*id);
    *id = 0;
}

void
mm_ims_wlan_free (MMImsWlan *self)
{
    clear_source (&self->route_id);
    clear_source (&self->level_id);
    clear_source (&self->poll_id);
    clear_source (&self->settle_id);
    if (self->route_fd >= 0)
        close (self->route_fd);
    if (self->level_fd >= 0)
        close (self->level_fd);
    g_free (self->dev);
    g_free (self);
}
