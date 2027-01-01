/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Replies and reports of the MediaTek modem of the MT6785, see
 * mm-modem-helpers-mtk-eccci.h.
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

#include "mm-modem-helpers.h"
#include "mm-modem-helpers-mtk-eccci.h"

/*****************************************************************************/
/* Addresses */

/* Number of leading one bits of a contiguous netmask, 0 if not one */
static guint
mask_to_prefix (const guint8 *mask,
                guint         len)
{
    guint    prefix = 0, i;
    gboolean zero = FALSE;

    for (i = 0; i < len * 8; i++) {
        gboolean bit = (mask[i / 8] >> (7 - i % 8)) & 1;

        if (bit && zero)
            return 0;
        if (bit)
            prefix++;
        else
            zero = TRUE;
    }
    return prefix;
}

/* "FE:80:0:..." with 16 bytes: the notation of the interface reports, no regular IPv6 one */
static GInetAddress *
address_from_hex_bytes (const gchar *s)
{
    g_auto(GStrv) parts = g_strsplit (s, ":", -1);
    guint8        bytes[16];
    guint         i;

    if (g_strv_length (parts) != 16)
        return NULL;
    for (i = 0; i < 16; i++) {
        gchar  *end;
        gulong  v;

        if (!g_ascii_isxdigit (parts[i][0]))
            return NULL;
        v = strtoul (parts[i], &end, 16);
        if (*end || v > 255)
            return NULL;
        bytes[i] = (guint8) v;
    }
    return g_inet_address_new_from_bytes (bytes, G_SOCKET_FAMILY_IPV6);
}

gboolean
mm_mtk_eccci_parse_address (const gchar  *field,
                            gchar       **out_v4,
                            guint        *out_v4_prefix,
                            gchar       **out_v6)
{
    g_autofree gchar        *s = NULL;
    g_auto(GStrv)            parts = NULL;
    g_autoptr(GInetAddress)  a = NULL;
    guint8                   bytes[32];
    guint                    n, i;
    gboolean                 any = FALSE;

    if (!field)
        return FALSE;
    s = g_strdup (field);
    g_strstrip (s);
    mm_strip_quotes (s);
    g_strstrip (s);
    if (!s[0])
        return FALSE;

    if (strchr (s, ':')) {
        a = g_inet_address_new_from_string (s);
        if (!a)
            a = address_from_hex_bytes (s);
        if (!a || g_inet_address_get_family (a) != G_SOCKET_FAMILY_IPV6 || g_inet_address_get_is_any (a))
            return FALSE;
        if (out_v6)
            *out_v6 = g_inet_address_to_string (a);
        return TRUE;
    }

    parts = g_strsplit (s, ".", -1);
    n = g_strv_length (parts);
    if (n != 4 && n != 8 && n != 16 && n != 32)
        return FALSE;
    for (i = 0; i < n; i++) {
        gchar  *end;
        gulong  v;

        v = strtoul (parts[i], &end, 10);
        if (end == parts[i] || *end || v > 255)
            return FALSE;
        bytes[i] = (guint8) v;
    }

    if (n == 4 || n == 8) {
        for (i = 0; i < 4; i++)
            any |= (bytes[i] != 0);
        if (!any)
            return FALSE;
        a = g_inet_address_new_from_bytes (bytes, G_SOCKET_FAMILY_IPV4);
        if (out_v4)
            *out_v4 = g_inet_address_to_string (a);
        if (out_v4_prefix && n == 8)
            *out_v4_prefix = mask_to_prefix (&bytes[4], 4);
        return TRUE;
    }

    for (i = 0; i < 16; i++)
        any |= (bytes[i] != 0);
    if (!any)
        return FALSE;
    a = g_inet_address_new_from_bytes (bytes, G_SOCKET_FAMILY_IPV6);
    if (out_v6)
        *out_v6 = g_inet_address_to_string (a);
    return TRUE;
}

/* Prefix and interface identifier; FALSE: no address with an identifier */
static gboolean
split_ipv6 (const gchar *str,
            guint8      *bytes,
            gboolean    *global)
{
    static const guint8     zero[8] = { 0 };
    g_autoptr(GInetAddress) address = NULL;

    address = g_inet_address_new_from_string (str);
    if (!address || g_inet_address_get_family (address) != G_SOCKET_FAMILY_IPV6)
        return FALSE;
    memcpy (bytes, g_inet_address_to_bytes (address), 16);
    *global = !g_inet_address_get_is_link_local (address) && memcmp (bytes, zero, 8) != 0;
    return memcmp (bytes + 8, zero, 8) != 0;
}

/* -1: nothing to compare */
static gint
same_ipv6 (const gchar *a,
           const gchar *b)
{
    guint8   a_bytes[16], b_bytes[16];
    gboolean a_global, b_global;

    if (!split_ipv6 (a, a_bytes, &a_global) || !split_ipv6 (b, b_bytes, &b_global))
        return -1;
    if (memcmp (a_bytes + 8, b_bytes + 8, 8) != 0)
        return 0;
    return !a_global || !b_global || memcmp (a_bytes, b_bytes, 8) == 0;
}

MMMtkEccciAddresses
mm_mtk_eccci_compare_addresses (const gchar *a_v4,
                                const gchar *a_v6,
                                const gchar *b_v4,
                                const gchar *b_v6)
{
    MMMtkEccciAddresses result = MM_MTK_ECCCI_ADDRESSES_UNKNOWN;

    if (a_v4 && b_v4) {
        if (!g_str_equal (a_v4, b_v4))
            return MM_MTK_ECCCI_ADDRESSES_DIFFERENT;
        result = MM_MTK_ECCCI_ADDRESSES_SAME;
    }
    if (a_v6 && b_v6) {
        gint same = same_ipv6 (a_v6, b_v6);

        if (same == 0)
            return MM_MTK_ECCCI_ADDRESSES_DIFFERENT;
        if (same > 0)
            result = MM_MTK_ECCCI_ADDRESSES_SAME;
    }
    return result;
}

void
mm_mtk_eccci_parse_eif_addresses (const gchar  *fields,
                                  gchar       **out_v4,
                                  gchar       **out_v6)
{
    g_auto(GStrv) parts = g_strsplit (fields, ",", -1);
    guint         i;

    *out_v4 = NULL;
    *out_v6 = NULL;
    for (i = 0; parts[i]; i++) {
        g_autofree gchar *v4 = NULL;
        g_autofree gchar *v6 = NULL;

        if (!mm_mtk_eccci_parse_address (parts[i], &v4, NULL, &v6))
            continue;
        if (v4 && !*out_v4)
            *out_v4 = g_steal_pointer (&v4);
        if (v6 && !*out_v6)
            *out_v6 = g_steal_pointer (&v6);
    }
}

/*****************************************************************************/
/* PDN details */

GStrv
mm_mtk_eccci_split_fields (const gchar *line,
                           const gchar *tag)
{
    GStrv fields;
    guint i;

    fields = g_strsplit (mm_strip_tag (line, tag), ",", -1);
    for (i = 0; fields[i]; i++) {
        g_strstrip (fields[i]);
        mm_strip_quotes (fields[i]);
        g_strstrip (fields[i]);
    }
    return fields;
}

static void
add_server (GPtrArray   *v4_list,
            GPtrArray   *v6_list,
            const gchar *field)
{
    g_autofree gchar *v4 = NULL;
    g_autofree gchar *v6 = NULL;

    if (!mm_mtk_eccci_parse_address (field, &v4, NULL, &v6))
        return;
    if (v4 && !g_ptr_array_find_with_equal_func (v4_list, v4, g_str_equal, NULL))
        g_ptr_array_add (v4_list, g_steal_pointer (&v4));
    if (v6 && !g_ptr_array_find_with_equal_func (v6_list, v6, g_str_equal, NULL))
        g_ptr_array_add (v6_list, g_steal_pointer (&v6));
}

/* 3GPP TS 24.301 9.3.2: 5 to 15 */
static gboolean
parse_ebi (const gchar *field,
           guint       *ebi)
{
    guint value;

    if (!mm_get_uint_from_str (field, &value) || value < 5 || value > 15)
        return FALSE;
    *ebi = value;
    return TRUE;
}

gboolean
mm_mtk_eccci_parse_dedicated_bearer (const gchar *response,
                                     guint        p_cid,
                                     guint       *cid,
                                     guint       *ebi)
{
    g_auto(GStrv) lines = g_strsplit_set (response, "\r\n", -1);
    guint         i;

    for (i = 0; lines[i]; i++) {
        g_auto(GStrv) fields = NULL;
        guint         id, parent;

        if (!g_str_has_prefix (lines[i], "+CGSCONTRDP:"))
            continue;
        fields = mm_mtk_eccci_split_fields (lines[i], "+CGSCONTRDP:");
        if (g_strv_length (fields) < 3 || !mm_get_uint_from_str (fields[0], &id) || (*cid && id != *cid) ||
            !mm_get_uint_from_str (fields[1], &parent) || parent != p_cid || !parse_ebi (fields[2], ebi))
            continue;
        *cid = id;
        return TRUE;
    }
    return FALSE;
}

MMMtkEccciPdnDetails *
mm_mtk_eccci_pdn_details_new (const gchar *response,
                              guint        cid)
{
    MMMtkEccciPdnDetails *details = g_new0 (MMMtkEccciPdnDetails, 1);
    g_auto(GStrv)         lines = NULL;
    guint                 i;

    details->dns4 = g_ptr_array_new_with_free_func (g_free);
    details->dns6 = g_ptr_array_new_with_free_func (g_free);
    details->pcscf4 = g_ptr_array_new_with_free_func (g_free);
    details->pcscf6 = g_ptr_array_new_with_free_func (g_free);
    details->signalling = -1;

    /*
     * Parsed here instead of with mm_3gpp_parse_cgcontrdp_response(), which
     * takes an IPv4 address without mask for the pre-9.4.0 layout (separate
     * mask field) and then shifts gateway and servers by one, and does not
     * know the P-CSCF. Here the old layout is only assumed when the field
     * after a plain IPv4 address really is a netmask.
     */
    lines = g_strsplit_set (response, "\r\n", -1);
    for (i = 0; lines[i]; i++) {
        g_auto(GStrv)     fields = NULL;
        g_autofree gchar *v4 = NULL;
        g_autofree gchar *v6 = NULL;
        guint             n, id, off = 0, prefix = 0;

        if (!g_str_has_prefix (lines[i], "+CGCONTRDP:"))
            continue;
        fields = mm_mtk_eccci_split_fields (lines[i], "+CGCONTRDP:");
        n = g_strv_length (fields);
        if (!n || !mm_get_uint_from_str (fields[0], &id) || id != cid)
            continue;
        details->lines++;
        if (n > 1 && !details->ebi)
            parse_ebi (fields[1], &details->ebi);

        if (n > 2 && fields[2][0]) {
            if (!details->apn)
                details->apn = g_strdup (fields[2]);
            else if (g_ascii_strcasecmp (details->apn, fields[2]) != 0)
                details->apn_differs = TRUE;
        }
        if (n > 3)
            mm_mtk_eccci_parse_address (fields[3], &v4, &prefix, &v6);
        if (n > 4 && v4 && !prefix && g_str_has_prefix (fields[4], "255.")) {
            g_autofree gchar *with_mask = g_strdup_printf ("%s.%s", v4, fields[4]);

            if (mm_mtk_eccci_parse_address (with_mask, NULL, &prefix, NULL) && prefix)
                off = 1;
        }
        if (v4 && !details->ipv4) {
            details->ipv4 = g_steal_pointer (&v4);
            details->ipv4_prefix = prefix;
        }
        if (v6 && !details->ipv6)
            details->ipv6 = g_steal_pointer (&v6);
        if (n > 4 + off && !details->ipv4_gateway)
            mm_mtk_eccci_parse_address (fields[4 + off], &details->ipv4_gateway, NULL, NULL);
        if (n > 5 + off)
            add_server (details->dns4, details->dns6, fields[5 + off]);
        if (n > 6 + off)
            add_server (details->dns4, details->dns6, fields[6 + off]);
        if (n > 7 + off)
            add_server (details->pcscf4, details->pcscf6, fields[7 + off]);
        if (n > 8 + off)
            add_server (details->pcscf4, details->pcscf6, fields[8 + off]);
        if (n > 9 + off && mm_get_uint_from_str (fields[9 + off], &id) && id <= 1)
            details->signalling = (gint) id;
    }
    return details;
}

void
mm_mtk_eccci_pdn_details_free (MMMtkEccciPdnDetails *details)
{
    g_free (details->apn);
    g_free (details->ipv4);
    g_free (details->ipv4_gateway);
    g_free (details->ipv6);
    g_ptr_array_unref (details->dns4);
    g_ptr_array_unref (details->dns6);
    g_ptr_array_unref (details->pcscf4);
    g_ptr_array_unref (details->pcscf6);
    g_free (details);
}

gboolean
mm_mtk_eccci_apn_matches (const gchar *apn,
                          const gchar *reported)
{
    const gchar *suffix;

    if (!mm_3gpp_cmp_apn_name (apn, reported))
        return FALSE;
    suffix = reported + strlen (apn);
    return !*suffix || g_regex_match_simple ("^[.]mnc[0-9]{3}[.]mcc[0-9]{3}[.]gprs$",
                                             suffix, G_REGEX_CASELESS, 0);
}

/*****************************************************************************/
/* Operators for IMS */

gchar *
mm_mtk_eccci_ims_operators (const gchar *operator_identifier)
{
    gsize len = operator_identifier ? strlen (operator_identifier) : 0;

    if ((len != 5 && len != 6) || strspn (operator_identifier, "0123456789") != len)
        return NULL;
    return g_strdup_printf ("11%u%s3%.3s", (guint) len - 3, operator_identifier + 3, operator_identifier);
}

gboolean
mm_mtk_eccci_ims_operators_are_set (const gchar *response,
                                    const gchar *operators)
{
    g_autoptr(GRegex)     r = NULL;
    g_autoptr(GMatchInfo) match_info = NULL;
    g_autofree gchar     *value = NULL;

    r = g_regex_new ("^\\s*\\+ECFGGET:\\s*\"mncmcc_whitelist\"\\s*,\\s*\"([^\"]*)\"\\s*$", G_REGEX_RAW, 0, NULL);
    g_assert (r);
    if (!response || !g_regex_match (r, response, 0, &match_info))
        return FALSE;
    value = g_match_info_fetch (match_info, 1);
    return g_strcmp0 (value, operators) == 0;
}

/*****************************************************************************/
/* IMS registration */

/* Bit of <features> in 3GPP TS 27.007: voice (MMTEL) over the packet domain */
#define CIREG_FEATURE_VOICE 0x1

gboolean
mm_mtk_eccci_parse_cireg_response (const gchar    *response,
                                   MMMtkEccciIms  *registered,
                                   MMMtkEccciIms  *voice,
                                   GError        **error)
{
    g_autoptr(GRegex)     r = NULL;
    g_autoptr(GMatchInfo) match_info = NULL;
    g_autofree gchar     *features = NULL;
    guint                 value = 0;

    *registered = MM_MTK_ECCCI_IMS_UNKNOWN;
    *voice = MM_MTK_ECCCI_IMS_UNKNOWN;

    /* exactly one complete reply, anything else says nothing */
    r = g_regex_new ("^\\s*\\+CIREG:[ \\t]*[0-2][ \\t]*,[ \\t]*([01])[ \\t]*"
                     "(?:,[ \\t]*\"?([0-9a-fA-F]{1,8})\"?[ \\t]*)?\\s*$", G_REGEX_RAW, 0, NULL);
    g_assert (r);
    if (!g_regex_match (r, response, 0, &match_info) ||
        !mm_get_uint_from_match_info (match_info, 1, &value)) {
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                             "couldn't parse the IMS registration");
        return FALSE;
    }
    if (!value) {
        *registered = MM_MTK_ECCCI_IMS_NO;
        *voice = MM_MTK_ECCCI_IMS_NO;
        return TRUE;
    }
    *registered = MM_MTK_ECCCI_IMS_YES;
    features = g_match_info_fetch (match_info, 2);
    if (features && features[0])
        *voice = (strtoul (features, NULL, 16) & CIREG_FEATURE_VOICE) ? MM_MTK_ECCCI_IMS_YES : MM_MTK_ECCCI_IMS_NO;
    return TRUE;
}

/*****************************************************************************/
/* Authentication on the SIM card */

gboolean
mm_mtk_eccci_is_hex (const gchar *str,
                     gsize        len)
{
    gsize i;

    for (i = 0; i < len; i++)
        if (!g_ascii_isxdigit (str[i]))
            return FALSE;
    return !str[len];
}

/* <length byte><value> at *p, before end; the value has least to most bytes */
static gboolean
take_value (const gchar **p,
            const gchar  *end,
            gsize         least,
            gsize         most,
            gchar        *out)
{
    gsize len;

    if (end - *p < 2)
        return FALSE;
    len = (gsize) (g_ascii_xdigit_value ((*p)[0]) * 16 + g_ascii_xdigit_value ((*p)[1]));
    *p += 2;
    if (len < least || len > most || (gsize) (end - *p) < 2 * len)
        return FALSE;
    memcpy (out, *p, 2 * len);
    out[2 * len] = '\0';
    *p += 2 * len;
    return TRUE;
}

void
mm_mtk_eccci_parse_cgla_response (const gchar   *response,
                                  MMMtkEccciAka *aka,
                                  guint         *more)
{
    const gchar *p;
    gchar       *end;
    guint64      digits;
    gsize        len;
    guint        sw;
    gchar        tag[3];

    /* no copies of the reply, as g_strsplit() or a regular expression would make: it can have the keys */
    memset (aka, 0, sizeof (*aka));
    aka->result = MM_MTK_ECCCI_AKA_ERROR;
    *more = 0;
    p = response + strspn (response, " \t\r\n");
    if (!g_str_has_prefix (p, "+CGLA:"))
        return;
    p += strlen ("+CGLA:");
    p += strspn (p, " \t");
    if (!g_ascii_isdigit (*p))
        return;
    digits = g_ascii_strtoull (p, &end, 10);
    p = end + strspn (end, " \t");
    if (*p++ != ',')
        return;
    p += strspn (p, " \t");
    if (*p++ != '"')
        return;
    len = strspn (p, "0123456789abcdefABCDEF");
    if (len != digits || len < 4 || p[len] != '"')
        return;

    sw = (guint) strtoul (p + len - 4, NULL, 16);
    if ((sw >> 8) == 0x61 && (sw & 0xff)) {
        *more = sw & 0xff;
        return;
    }
    /* 91xx: done, and the card has a command for the phone */
    if (sw != 0x9000 && (sw >> 8) != 0x91) {
        aka->result = (sw == 0x9862) ? MM_MTK_ECCCI_AKA_MAC : MM_MTK_ECCCI_AKA_REFUSED;
        return;
    }
    if (len < 6)
        return;
    memcpy (tag, p, 2);
    tag[2] = '\0';
    /* the lengths may not reach into the status word */
    end = (gchar *) p + len - 4;
    p += 2;
    if (g_ascii_strcasecmp (tag, "DB") == 0) {
        /* what follows is the key for GSM, if the card has one */
        if (take_value (&p, end, 4, 16, aka->res) && take_value (&p, end, 16, 16, aka->ck) &&
            take_value (&p, end, 16, 16, aka->ik))
            aka->result = MM_MTK_ECCCI_AKA_OK;
    } else if (g_ascii_strcasecmp (tag, "DC") == 0) {
        if (take_value (&p, end, 14, 14, aka->auts))
            aka->result = MM_MTK_ECCCI_AKA_SYNC;
    }
    if (aka->result == MM_MTK_ECCCI_AKA_ERROR)
        explicit_bzero (aka, sizeof (*aka)); /* zero is MM_MTK_ECCCI_AKA_ERROR */
}
