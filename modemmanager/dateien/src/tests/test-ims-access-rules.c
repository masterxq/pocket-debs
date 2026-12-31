/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */

#include <config.h>

#include <glib.h>

#include <libmm-glib.h>

#include "mm-ims-access-rules.h"
#include "mm-log-test.h"

#define LTE  MM_IMS_ACCESS_LTE
#define WLAN MM_IMS_ACCESS_WLAN

static MMImsAccess
choose (MMImsPreference preference,
        MMImsAccess     access,
        gint            rssi, /* 1: no WLAN */
        MMImsCell       cell,
        gint            rsrp)
{
    MMImsSituation now = {
        .preference = preference,
        .access     = access,
        .wlan       = rssi != 1,
        .wlan_rssi  = rssi,
        .cell       = cell,
        .lte_rsrp   = rsrp,
    };

    return mm_ims_access_rules_choose (&now);
}

static void
test_preference (void)
{
    g_assert_cmpint (mm_ims_access_rules_preference ("262", "01", FALSE), ==, MM_IMS_PREFER_IMS);
    g_assert_cmpint (mm_ims_access_rules_preference ("262", "02", FALSE), ==, MM_IMS_PREFER_WLAN);
    g_assert_cmpint (mm_ims_access_rules_preference ("262", "02", TRUE), ==, MM_IMS_PREFER_CELLULAR);
    g_assert_cmpint (mm_ims_access_rules_preference ("262", "23", FALSE), ==, MM_IMS_PREFER_WLAN);
    g_assert_cmpint (mm_ims_access_rules_preference ("262", "1", FALSE), ==, MM_IMS_PREFER_WLAN);
    g_assert_cmpint (mm_ims_access_rules_preference (NULL, NULL, FALSE), ==, MM_IMS_PREFER_WLAN);
}

static void
test_all (void)
{
    MMImsPreference p;
    MMImsAccess     a;

    for (p = MM_IMS_PREFER_WLAN; p <= MM_IMS_PREFER_CELLULAR; p++) {
        for (a = LTE; a <= WLAN; a++) {
            /* no WLAN: nothing to choose */
            g_assert_cmpint (choose (p, a, 1, MM_IMS_CELL_NONE, 0), ==, LTE);
            g_assert_cmpint (choose (p, a, 1, MM_IMS_CELL_IMS, -130), ==, LTE);
            /* no mobile network: any WLAN */
            g_assert_cmpint (choose (p, a, -95, MM_IMS_CELL_NONE, 0), ==, WLAN);
            /* a poor WLAN is not taken while there is another way */
            g_assert_cmpint (choose (p, a, -86, MM_IMS_CELL_VOICE, 0), ==, LTE);
            g_assert_cmpint (choose (p, a, -86, MM_IMS_CELL_IMS, -90), ==, LTE);
        }
    }
}

static void
test_wlan (void)
{
    g_assert_cmpint (choose (MM_IMS_PREFER_WLAN, LTE, -60, MM_IMS_CELL_IMS, -80), ==, WLAN);
    g_assert_cmpint (choose (MM_IMS_PREFER_WLAN, LTE, 0, MM_IMS_CELL_IMS, 0), ==, WLAN);
    /* between the levels it stays where it is */
    g_assert_cmpint (choose (MM_IMS_PREFER_WLAN, LTE, -76, MM_IMS_CELL_IMS, -80), ==, LTE);
    g_assert_cmpint (choose (MM_IMS_PREFER_WLAN, LTE, -75, MM_IMS_CELL_IMS, -80), ==, WLAN);
    g_assert_cmpint (choose (MM_IMS_PREFER_WLAN, WLAN, -85, MM_IMS_CELL_IMS, -80), ==, WLAN);
}

static void
test_ims (void)
{
    g_assert_cmpint (choose (MM_IMS_PREFER_IMS, LTE, -50, MM_IMS_CELL_IMS, -90), ==, LTE);
    g_assert_cmpint (choose (MM_IMS_PREFER_IMS, LTE, -50, MM_IMS_CELL_VOICE, 0), ==, WLAN);
    g_assert_cmpint (choose (MM_IMS_PREFER_IMS, LTE, -50, MM_IMS_CELL_IMS, -116), ==, LTE);
    g_assert_cmpint (choose (MM_IMS_PREFER_IMS, LTE, -50, MM_IMS_CELL_IMS, -117), ==, WLAN);
    g_assert_cmpint (choose (MM_IMS_PREFER_IMS, WLAN, -50, MM_IMS_CELL_IMS, -107), ==, WLAN);
    g_assert_cmpint (choose (MM_IMS_PREFER_IMS, WLAN, -50, MM_IMS_CELL_IMS, -106), ==, LTE);
}

static void
test_cellular (void)
{
    g_assert_cmpint (choose (MM_IMS_PREFER_CELLULAR, LTE, -50, MM_IMS_CELL_VOICE, 0), ==, LTE);
    g_assert_cmpint (choose (MM_IMS_PREFER_CELLULAR, WLAN, -50, MM_IMS_CELL_VOICE, 0), ==, LTE);
    g_assert_cmpint (choose (MM_IMS_PREFER_CELLULAR, LTE, -50, MM_IMS_CELL_IMS, -120), ==, WLAN);
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);

    g_test_add_func ("/MM/ims-access-rules/preference", test_preference);
    g_test_add_func ("/MM/ims-access-rules/all", test_all);
    g_test_add_func ("/MM/ims-access-rules/prefer-wlan", test_wlan);
    g_test_add_func ("/MM/ims-access-rules/prefer-ims", test_ims);
    g_test_add_func ("/MM/ims-access-rules/prefer-cellular", test_cellular);

    return g_test_run ();
}
