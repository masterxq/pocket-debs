/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/* All addresses are from the ranges for documentation. */

#include <config.h>
#include <locale.h>

#include <glib.h>

#include <ModemManager.h>
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-log-test.h"
#include "mm-modem-helpers-mtk-eccci.h"

/* 2001:db8:0:1::<last> as the modem writes it */
#define V6(last) "32.1.13.184.0.0.0.1.0.0.0.0.0.0.0." last
#define MASK64   ".255.255.255.255.255.255.255.255.0.0.0.0.0.0.0.0"

static void
test_address (void)
{
    static const struct {
        const gchar *field, *v4, *v6;
        guint        prefix;
    } t[] = {
        { "\"192.0.2.10\"",               "192.0.2.10", NULL, 0 },
        { "192.0.2.10.255.255.255.0",     "192.0.2.10", NULL, 24 },
        { "192.0.2.10.255.0.255.0",       "192.0.2.10", NULL, 0 },
        { V6 ("10"),                      NULL, "2001:db8:0:1::a", 0 },
        { V6 ("10") MASK64,               NULL, "2001:db8:0:1::a", 0 },
        { "2001:db8::1",                  NULL, "2001:db8::1", 0 },
        { "FE:80:0:0:0:0:0:0:0:0:0:0:0:0:12:34", NULL, "fe80::1234", 0 },
        { "FE:80:0:0:0:0:0:0:0:0:0:0:0:0:12",    NULL, NULL, 0 },
        { "FE:80:0:0:0:0:0:0:0:0:0:0:0:0:12:134", NULL, NULL, 0 },
        { "0.0.0.0", NULL, NULL, 0 }, { "::", NULL, NULL, 0 }, { "", NULL, NULL, 0 }, { "0", NULL, NULL, 0 },
        { "192.0.2", NULL, NULL, 0 }, { "192.0.2.256", NULL, NULL, 0 }, { NULL, NULL, NULL, 0 },
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (t); i++) {
        g_autofree gchar *v4 = NULL;
        g_autofree gchar *v6 = NULL;
        guint             prefix = 0;

        g_assert_cmpint (mm_mtk_eccci_parse_address (t[i].field, &v4, &prefix, &v6), ==, t[i].v4 || t[i].v6);
        g_assert_cmpstr (v4, ==, t[i].v4);
        g_assert_cmpstr (v6, ==, t[i].v6);
        g_assert_cmpuint (prefix, ==, t[i].prefix);
    }
}

static void
check_list (GPtrArray   *list,
            const gchar *expected)
{
    GString *s = g_string_new (NULL);
    guint    i;

    for (i = 0; i < list->len; i++)
        g_string_append_printf (s, "%s%s", i ? " " : "", (const gchar *) g_ptr_array_index (list, i));
    g_assert_cmpstr (s->str, ==, expected);
    g_string_free (s, TRUE);
}

static void
test_details (void)
{
    static const struct {
        const gchar *response, *apn, *v4, *gateway, *v6, *dns4, *dns6, *pcscf4, *pcscf6;
        guint        lines, prefix;
        gint         signalling;
        gboolean     differs;
    } t[] = {
        /* three P-CSCF need a second line, and one is repeated */
        { "+CGCONTRDP: 1,6,\"ims.mnc001.mcc001.gprs\",\"" V6 ("10") MASK64 "\",\"\",\"\",\"\",\"" V6 ("81") "\",\"" V6 ("82") "\",1\r\n"
          "+CGCONTRDP: 1,6,\"ims.mnc001.mcc001.gprs\",\"" V6 ("10") MASK64 "\",\"\",\"\",\"\",\"" V6 ("83") "\",\"" V6 ("81") "\",1",
          "ims.mnc001.mcc001.gprs", NULL, NULL, "2001:db8:0:1::a", "", "", "",
          "2001:db8:0:1::51 2001:db8:0:1::52 2001:db8:0:1::53", 2, 0, 1, FALSE },
        /* both families, DNS and P-CSCF stay apart */
        { "+CGCONTRDP: 1,5,\"ims\",\"192.0.2.10.255.255.255.0\",\"192.0.2.1\",\"192.0.2.53\",\"\",\"192.0.2.81\",\"\",0\r\n"
          "+CGCONTRDP: 1,5,\"ims\",\"" V6 ("10") "\",\"\",\"" V6 ("53") "\",\"\",\"" V6 ("81") "\"",
          "ims", "192.0.2.10", "192.0.2.1", "2001:db8:0:1::a", "192.0.2.53", "2001:db8:0:1::35", "192.0.2.81",
          "2001:db8:0:1::51", 2, 24, 0, FALSE },
        /* the mask as a field of its own shifts the rest by one */
        { "+CGCONTRDP: 1,5,\"ims\",\"192.0.2.10\",\"255.255.255.0\",\"192.0.2.1\",\"192.0.2.53\",\"192.0.2.54\",\"192.0.2.81\",\"192.0.2.82\",1",
          "ims", "192.0.2.10", "192.0.2.1", NULL, "192.0.2.53 192.0.2.54", "", "192.0.2.81 192.0.2.82", "", 1, 24, 1, FALSE },
        /* missing fields */
        { "+CGCONTRDP: 1,5,\"ims\",\"" V6 ("10") "\"", "ims", NULL, NULL, "2001:db8:0:1::a", "", "", "", "", 1, 0, -1, FALSE },
        { "+CGCONTRDP: 1,5,\"ims\"", "ims", NULL, NULL, NULL, "", "", "", "", 1, 0, -1, FALSE },
        { "+CGCONTRDP: 1", NULL, NULL, NULL, NULL, "", "", "", "", 1, 0, -1, FALSE },
        { "+CGCONTRDP: 1,5,\"ims\",\"\",\"\",\"\",\"\",\"\",\"\",7", "ims", NULL, NULL, NULL, "", "", "", "", 1, 0, -1, FALSE },
        { "", NULL, NULL, NULL, NULL, "", "", "", "", 0, 0, -1, FALSE },
        /* another PDN, and one line of each */
        { "+CGCONTRDP: 11,5,\"internet\",\"192.0.2.10\"", NULL, NULL, NULL, NULL, "", "", "", "", 0, 0, -1, FALSE },
        { "+CGCONTRDP: 1,5,\"ims\"\r\n+CGCONTRDP: 1,5,\"internet\"", "ims", NULL, NULL, NULL, "", "", "", "", 2, 0, -1, TRUE },
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (t); i++) {
        g_autoptr(MMMtkEccciPdnDetails) d = mm_mtk_eccci_pdn_details_new (t[i].response, 1);

        g_assert_cmpuint (d->lines, ==, t[i].lines);
        g_assert_cmpstr (d->apn, ==, t[i].apn);
        g_assert_cmpint (d->apn_differs, ==, t[i].differs);
        g_assert_cmpstr (d->ipv4, ==, t[i].v4);
        g_assert_cmpuint (d->ipv4_prefix, ==, t[i].prefix);
        g_assert_cmpstr (d->ipv4_gateway, ==, t[i].gateway);
        g_assert_cmpstr (d->ipv6, ==, t[i].v6);
        check_list (d->dns4, t[i].dns4);
        check_list (d->dns6, t[i].dns6);
        check_list (d->pcscf4, t[i].pcscf4);
        check_list (d->pcscf6, t[i].pcscf6);
        g_assert_cmpint (d->signalling, ==, t[i].signalling);
    }
}

static void
test_apn (void)
{
    g_assert_true (mm_mtk_eccci_apn_matches ("ims", "ims"));
    g_assert_true (mm_mtk_eccci_apn_matches ("ims", "IMS.mnc001.mcc001.gprs"));
    g_assert_false (mm_mtk_eccci_apn_matches ("ims", "imsx"));
    g_assert_false (mm_mtk_eccci_apn_matches ("ims", "ims.mnc001"));
    g_assert_false (mm_mtk_eccci_apn_matches ("ims", "ims.internet"));
    g_assert_false (mm_mtk_eccci_apn_matches ("ims", "im"));
    g_assert_false (mm_mtk_eccci_apn_matches ("ims", ""));
}

static void
test_same_pdn (void)
{
    static const struct {
        const gchar *a4, *a6, *b4, *b6;
        MMMtkEccciAddresses result;
    } t[] = {
        { "192.0.2.10", NULL, "192.0.2.10", NULL, MM_MTK_ECCCI_ADDRESSES_SAME },
        { "192.0.2.10", NULL, "192.0.2.11", NULL, MM_MTK_ECCCI_ADDRESSES_DIFFERENT },
        { NULL, "fe80::a", NULL, "2001:db8::a", MM_MTK_ECCCI_ADDRESSES_SAME },
        { NULL, "fe80::a", NULL, "2001:db8::b", MM_MTK_ECCCI_ADDRESSES_DIFFERENT },
        { NULL, "2001:db8:0:1::a", NULL, "2001:db8:0:2::a", MM_MTK_ECCCI_ADDRESSES_DIFFERENT },
        { NULL, "::a", NULL, "2001:db8:0:2::a", MM_MTK_ECCCI_ADDRESSES_SAME },
        { NULL, "2001:db8::", NULL, "2001:db8::", MM_MTK_ECCCI_ADDRESSES_UNKNOWN },
        /* one family the same is not enough */
        { "192.0.2.10", "fe80::a", "192.0.2.10", "fe80::b", MM_MTK_ECCCI_ADDRESSES_DIFFERENT },
        { "192.0.2.10", "fe80::a", NULL, "fe80::a", MM_MTK_ECCCI_ADDRESSES_SAME },
        { "192.0.2.10", NULL, NULL, "fe80::a", MM_MTK_ECCCI_ADDRESSES_UNKNOWN },
        { NULL, NULL, NULL, NULL, MM_MTK_ECCCI_ADDRESSES_UNKNOWN },
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (t); i++) {
        g_assert_cmpint (mm_mtk_eccci_compare_addresses (t[i].a4, t[i].a6, t[i].b4, t[i].b6), ==, t[i].result);
        g_assert_cmpint (mm_mtk_eccci_compare_addresses (t[i].b4, t[i].b6, t[i].a4, t[i].a6), ==, t[i].result);
    }
}

static void
test_eif (void)
{
    static const struct {
        const gchar *fields, *v4, *v6;
    } t[] = {
        { ", \"192.0.2.10\", 0", "192.0.2.10", NULL },
        { ", FE:80:0:0:0:0:0:0:0:0:0:0:0:0:12:34, 0", NULL, "fe80::1234" },
        { ", 192.0.2.10, FE:80:0:0:0:0:0:0:0:0:0:0:0:0:12:34, 0", "192.0.2.10", "fe80::1234" },
        { ", \"192.0.2.10\", \"\"", "192.0.2.10", NULL },
        { ", 0", NULL, NULL }, { "", NULL, NULL },
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (t); i++) {
        g_autofree gchar *v4 = NULL;
        g_autofree gchar *v6 = NULL;

        mm_mtk_eccci_parse_eif_addresses (t[i].fields, &v4, &v6);
        g_assert_cmpstr (v4, ==, t[i].v4);
        g_assert_cmpstr (v6, ==, t[i].v6);
    }
}

static void
test_cireg (void)
{
    static const struct {
        const gchar   *response;
        MMMtkEccciIms  registered, voice;
    } t[] = {
        { "+CIREG: 0,0",            MM_MTK_ECCCI_IMS_NO,  MM_MTK_ECCCI_IMS_NO },
        { "+CIREG: 2,1,00000005",   MM_MTK_ECCCI_IMS_YES, MM_MTK_ECCCI_IMS_YES },
        { "\r\n+CIREG: 0,1,\"4\"\r\n", MM_MTK_ECCCI_IMS_YES, MM_MTK_ECCCI_IMS_NO },
        { "+CIREG: 0,1",            MM_MTK_ECCCI_IMS_YES, MM_MTK_ECCCI_IMS_UNKNOWN },
        { "+CIREG: 2,0,1",          MM_MTK_ECCCI_IMS_NO,  MM_MTK_ECCCI_IMS_NO },
        /* no complete or no unique reply */
        { "",                       MM_MTK_ECCCI_IMS_UNKNOWN, MM_MTK_ECCCI_IMS_UNKNOWN },
        { "+CIREG: 1",              MM_MTK_ECCCI_IMS_UNKNOWN, MM_MTK_ECCCI_IMS_UNKNOWN },
        { "+CIREG: 0,2",            MM_MTK_ECCCI_IMS_UNKNOWN, MM_MTK_ECCCI_IMS_UNKNOWN },
        { "+CIREG: 0,1,xyz",        MM_MTK_ECCCI_IMS_UNKNOWN, MM_MTK_ECCCI_IMS_UNKNOWN },
        { "+CIREG: 0,1,123456789",  MM_MTK_ECCCI_IMS_UNKNOWN, MM_MTK_ECCCI_IMS_UNKNOWN },
        { "+CIREGU: 1,5",           MM_MTK_ECCCI_IMS_UNKNOWN, MM_MTK_ECCCI_IMS_UNKNOWN },
        { "+CIREG: 0,1\r\n+CIREG: 0,0", MM_MTK_ECCCI_IMS_UNKNOWN, MM_MTK_ECCCI_IMS_UNKNOWN },
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (t); i++) {
        g_autoptr(GError) error = NULL;
        MMMtkEccciIms     registered, voice;
        gboolean          ok;

        ok = mm_mtk_eccci_parse_cireg_response (t[i].response, &registered, &voice, &error);
        g_assert_cmpint (ok, ==, t[i].registered != MM_MTK_ECCCI_IMS_UNKNOWN);
        g_assert_cmpint (ok, ==, !error);
        g_assert_cmpint (registered, ==, t[i].registered);
        g_assert_cmpint (voice, ==, t[i].voice);
    }
}

#define RES8  "0001020304050607"
#define KEY_C "101112131415161718191A1B1C1D1E1F"
#define KEY_I "202122232425262728292a2b2c2d2e2f"
#define AUTS  "3031323334353637383940414243"

static void
test_cgla (void)
{
    /* the number of digits is put in front */
    static const struct {
        const gchar         *data;
        MMMtkEccciAkaResult  result;
        const gchar         *res;
        guint                more;
    } t[] = {
        { "DB08" RES8 "10" KEY_C "10" KEY_I "9000",                   MM_MTK_ECCCI_AKA_OK, RES8, 0 },
        { "db04AABBCCDD10" KEY_C "10" KEY_I "0800112233445566779000", MM_MTK_ECCCI_AKA_OK, "AABBCCDD", 0 },
        { "DB08" RES8 "10" KEY_C "10" KEY_I "9112",                   MM_MTK_ECCCI_AKA_OK, RES8, 0 },
        { "DC0E" AUTS "9000",                                         MM_MTK_ECCCI_AKA_SYNC, NULL, 0 },
        { "9862",                                                     MM_MTK_ECCCI_AKA_MAC, NULL, 0 },
        { "6985",                                                     MM_MTK_ECCCI_AKA_REFUSED, NULL, 0 },
        { "6a82",                                                     MM_MTK_ECCCI_AKA_REFUSED, NULL, 0 },
        { "6135",                                                     MM_MTK_ECCCI_AKA_ERROR, NULL, 0x35 },
        /* wrong lengths, incomplete, something else */
        { "DB08" RES8 "10" KEY_C "102021229000",                      MM_MTK_ECCCI_AKA_ERROR, NULL, 0 },
        { "DB08" RES8 "10" KEY_C "10202122232425262728292a2b2c2d9000", MM_MTK_ECCCI_AKA_ERROR, NULL, 0 },
        { "DB08" RES8 "0F" KEY_C "10" KEY_I "9000",                   MM_MTK_ECCCI_AKA_ERROR, NULL, 0 },
        { "DB03AABBCC10" KEY_C "10" KEY_I "9000",                     MM_MTK_ECCCI_AKA_ERROR, NULL, 0 },
        { "DB11" RES8 RES8 "00" "10" KEY_C "10" KEY_I "9000",         MM_MTK_ECCCI_AKA_ERROR, NULL, 0 },
        { "DC0D" AUTS "9000",                                         MM_MTK_ECCCI_AKA_ERROR, NULL, 0 },
        { "DB08" RES8 "10" KEY_C "x" KEY_I "9000",                    MM_MTK_ECCCI_AKA_ERROR, NULL, 0 },
        { "DB9000",                                                   MM_MTK_ECCCI_AKA_ERROR, NULL, 0 },
        { "9000",                                                     MM_MTK_ECCCI_AKA_ERROR, NULL, 0 },
        { "",                                                         MM_MTK_ECCCI_AKA_ERROR, NULL, 0 },
    };
    static const gchar *other[] = {
        "", "+CGLA:", "+CGLA: 4", "+CGLA: 4,", "+CGLA: 4,\"", "+CGLA: 4,\"9862", "+CGLA: 4,9862", "+CGLA: 6,\"9862\"",
        "+CGLA: ,\"9862\"", "+CGLA: -4,\"9862\"", "+ESIMAPP: 1,0",
    };
    MMMtkEccciAka aka;
    guint         more;
    guint         i;

    for (i = 0; i < G_N_ELEMENTS (t); i++) {
        g_autofree gchar *response = g_strdup_printf ("%s+CGLA: %u,\"%s\"", i % 2 ? "\r\n" : "", (guint) strlen (t[i].data), t[i].data);

        mm_mtk_eccci_parse_cgla_response (response, &aka, &more);
        g_assert_cmpint (aka.result, ==, t[i].result);
        g_assert_cmpuint (more, ==, t[i].more);
        g_assert_cmpstr (aka.res, ==, t[i].res ? t[i].res : "");
        g_assert_cmpstr (aka.ck, ==, t[i].res ? KEY_C : "");
        g_assert_cmpstr (aka.ik, ==, t[i].res ? KEY_I : "");
        g_assert_cmpstr (aka.auts, ==, t[i].result == MM_MTK_ECCCI_AKA_SYNC ? AUTS : "");
    }
    for (i = 0; i < G_N_ELEMENTS (other); i++) {
        mm_mtk_eccci_parse_cgla_response (other[i], &aka, &more);
        g_assert_cmpint (aka.result, ==, MM_MTK_ECCCI_AKA_ERROR);
        g_assert_cmpuint (more, ==, 0);
    }
    g_assert (mm_mtk_eccci_is_hex ("09afAF", 6));
    g_assert (!mm_mtk_eccci_is_hex ("09afAF", 5));
    g_assert (!mm_mtk_eccci_is_hex ("09afAF", 7));
    g_assert (!mm_mtk_eccci_is_hex ("09afAg", 6));
}

static void
test_bearer_identity (void)
{
    static const struct {
        const gchar *response;
        guint        ebi;
    } pdn[] = {
        { "+CGCONTRDP: 1,5,\"ims\"", 5 },
        { "+CGCONTRDP: 1,15,\"ims\"", 15 },
        /* the first line that has one; not that of another PDN */
        { "+CGCONTRDP: 2,7,\"ims\"\r\n+CGCONTRDP: 1,,\"ims\"\r\n+CGCONTRDP: 1,6,\"ims\"", 6 },
        { "+CGCONTRDP: 1,4,\"ims\"", 0 },
        { "+CGCONTRDP: 1,16,\"ims\"", 0 },
        { "+CGCONTRDP: 1,0,\"ims\"", 0 },
        { "+CGCONTRDP: 1,\"\",\"ims\"", 0 },
        { "+CGCONTRDP: 1", 0 },
        { "", 0 },
    };
    static const struct {
        const gchar *response;
        guint        cid; /* asked for */
        guint        found;
        guint        ebi;
    } dedicated[] = {
        { "+CGSCONTRDP: 11,1,7,0", 11, 11, 7 },
        { "+CGSCONTRDP: 11,1,7", 0, 11, 7 },
        { "\r\n+CGSCONTRDP: 10,2,6,0\r\n+CGSCONTRDP: 11,1,7,0\r\n+CGSCONTRDP: 12,1,8,0\r\n", 0, 11, 7 },
        { "+CGSCONTRDP: 11,1,7,0\r\n+CGSCONTRDP: 12,1,8,0", 12, 12, 8 },
        { "+CGSCONTRDP: 11,2,7,0", 0, 0, 0 },
        { "+CGSCONTRDP: 11,1,7,0", 12, 0, 0 },
        { "+CGSCONTRDP: 11,1,4,0\r\n+CGSCONTRDP: 12,1,16,0", 0, 0, 0 },
        { "+CGSCONTRDP: 11,1", 0, 0, 0 },
        { "+CGCONTRDP: 11,1,7,0", 0, 0, 0 },
        { "", 0, 0, 0 },
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (pdn); i++) {
        g_autoptr(MMMtkEccciPdnDetails) d = mm_mtk_eccci_pdn_details_new (pdn[i].response, 1);

        g_assert_cmpuint (d->ebi, ==, pdn[i].ebi);
    }
    for (i = 0; i < G_N_ELEMENTS (dedicated); i++) {
        guint cid = dedicated[i].cid;
        guint ebi = 0;

        g_assert_cmpint (mm_mtk_eccci_parse_dedicated_bearer (dedicated[i].response, 1, &cid, &ebi), ==, !!dedicated[i].ebi);
        g_assert_cmpuint (cid, ==, dedicated[i].ebi ? dedicated[i].found : dedicated[i].cid);
        g_assert_cmpuint (ebi, ==, dedicated[i].ebi);
    }
}

static void
test_ims_operators (void)
{
    static const struct {
        const gchar *operator;
        const gchar *value;
    } t[] = {
        { "26223", "112233262" },
        { "26203", "112033262" },
        { "00101", "112013001" },
        { "310260", "1132603310" },
        { "310004", "1130043310" },
        { "2622", NULL }, { "2622345", NULL }, { "26x23", NULL }, { "", NULL }, { NULL, NULL }
    };
    static const struct {
        const gchar *response;
        const gchar *value;
        gboolean     set;
    } r[] = {
        { "+ECFGGET:\"mncmcc_whitelist\",\"112233262\"\r\n",      "112233262",  TRUE },
        { "\r\n+ECFGGET: \"mncmcc_whitelist\", \"1132603310\"", "1132603310", TRUE },
        { "+ECFGGET:\"mncmcc_whitelist\",\"\"",                  "112233262",  FALSE },
        { "+ECFGGET:\"mncmcc_whitelist\",\"1122332620\"",        "112233262",  FALSE },
        { "+ECFGGET:\"operator_code\",\"112233262\"",            "112233262",  FALSE },
        { "",                                                    "112233262",  FALSE },
        { NULL,                                                  "112233262",  FALSE }
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (t); i++) {
        g_autofree gchar *value = mm_mtk_eccci_ims_operators (t[i].operator);

        g_assert_cmpstr (value, ==, t[i].value);
    }
    for (i = 0; i < G_N_ELEMENTS (r); i++)
        g_assert_cmpint (mm_mtk_eccci_ims_operators_are_set (r[i].response, r[i].value), ==, r[i].set);
}

int main (int argc, char **argv)
{
    setlocale (LC_ALL, "");
    g_test_init (&argc, &argv, NULL);

    g_test_add_func ("/MM/mtk-eccci/address", test_address);
    g_test_add_func ("/MM/mtk-eccci/cgcontrdp", test_details);
    g_test_add_func ("/MM/mtk-eccci/bearer-identity", test_bearer_identity);
    g_test_add_func ("/MM/mtk-eccci/apn", test_apn);
    g_test_add_func ("/MM/mtk-eccci/same-pdn", test_same_pdn);
    g_test_add_func ("/MM/mtk-eccci/eif", test_eif);
    g_test_add_func ("/MM/mtk-eccci/ims-operators", test_ims_operators);
    g_test_add_func ("/MM/mtk-eccci/cireg", test_cireg);
    g_test_add_func ("/MM/mtk-eccci/cgla", test_cgla);

    return g_test_run ();
}
