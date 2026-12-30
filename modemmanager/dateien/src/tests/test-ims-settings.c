/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <string.h>
#include <glib/gstdio.h>

#include "mm-ims-settings.h"
#include "mm-log-test.h"

/* invented */
#define ICCID_A "8949000000000000001"
#define ICCID_B "8949000000000000002"

static gchar *
write_file (const gchar *root,
            const gchar *name,
            const gchar *contents,
            gssize       length)
{
    gchar             *path = g_strconcat (root, name, NULL);
    g_autofree gchar  *directory = g_path_get_dirname (path);
    g_autoptr(GError)  error = NULL;

    g_assert_cmpint (g_mkdir_with_parents (directory, 0700), ==, 0);
    if (contents) {
        g_file_set_contents (path, contents, length, &error);
        g_assert_no_error (error);
    } else
        g_unlink (path);
    return path;
}

static void
check_model (const gchar *root,
             const gchar *package,
             const gchar *owner,
             gboolean     volte,
             gboolean     vowifi)
{
    g_autofree gchar *file = write_file (root, MM_IMS_MODEL_FILE, package, -1);
    g_autofree gchar *file_owner = write_file (root, MM_IMS_MODEL_FILE_OWNER, owner, -1);
    gboolean          offered[MM_IMS_ACCESS_N] = { TRUE, TRUE };

    mm_ims_settings_load_model (root, offered, NULL);
    if (offered[MM_IMS_ACCESS_LTE] != volte || offered[MM_IMS_ACCESS_WLAN] != vowifi)
        g_error ("package <%s>, owner <%s>: got %d %d", package ? package : "none", owner ? owner : "none",
                 offered[MM_IMS_ACCESS_LTE], offered[MM_IMS_ACCESS_WLAN]);
}

static void
test_model (void)
{
    const gchar      *root = g_get_user_data_dir (); /* of this test only */
    g_autofree gchar *file = g_strconcat (root, MM_IMS_MODEL_FILE_OWNER, NULL);
    gboolean          offered[MM_IMS_ACCESS_N];

    check_model (root, NULL, NULL, FALSE, FALSE);
    check_model (root, "", NULL, FALSE, FALSE);
    check_model (root, "# comment\nIMS_VOLTE=yes\n", NULL, TRUE, FALSE);
    check_model (root, "IMS_VOWIFI=\"yes\" # comment\n", NULL, FALSE, TRUE);
    check_model (root, "  IMS_VOLTE='yes'\nIMS_VOWIFI=yes", NULL, TRUE, TRUE);
    check_model (root, NULL, "IMS_VOLTE=yes\n", TRUE, FALSE);
    /* the file of the owner counts, key by key */
    check_model (root, "IMS_VOLTE=yes\nIMS_VOWIFI=yes\n", "IMS_VOLTE=no\n", FALSE, TRUE);
    check_model (root, "IMS_VOLTE=no\n", "IMS_VOLTE=yes\n", TRUE, FALSE);
    /* anything invalid is no, not the value of the package */
    check_model (root, "IMS_VOLTE=yes\n", "IMS_VOLTE=\n", FALSE, FALSE);
    check_model (root, "IMS_VOLTE=yes\n", "IMS_VOLTE=\"no\n", FALSE, FALSE);
    check_model (root, "IMS_VOLTE=yes\n", "IMS_VOLTE = yes\n", FALSE, FALSE);
    check_model (root, "IMS_VOLTE=1\nIMS_VOWIFI=true\n", NULL, FALSE, FALSE);
    check_model (root, "IMS_VOLTE=YES\nIMS_VOWIFI=yes no\n", NULL, FALSE, FALSE);
    check_model (root, "#IMS_VOLTE=yes\nXIMS_VOLTE=yes\nIMS_VOWIFI2=yes\n", NULL, FALSE, FALSE);
    /* a file that cannot be read */
    check_model (root, "IMS_VOLTE=yes\n", NULL, TRUE, FALSE);
    g_assert_cmpint (g_mkdir (file, 0700), ==, 0);
    mm_ims_settings_load_model (root, offered, NULL);
    g_assert_false (offered[MM_IMS_ACCESS_LTE]);
}

static void
check_desired (const gchar *root,
               const gchar *iccid,
               gboolean     volte,
               gboolean     vowifi)
{
    g_autoptr(GError) error = NULL;
    gboolean          desired[MM_IMS_ACCESS_N] = { !volte, !vowifi };

    g_assert_true (mm_ims_settings_load_desired (root, iccid, desired, NULL, &error));
    g_assert_no_error (error);
    g_assert_cmpint (desired[MM_IMS_ACCESS_LTE], ==, volte);
    g_assert_cmpint (desired[MM_IMS_ACCESS_WLAN], ==, vowifi);
}

static void
store (const gchar *root,
       const gchar *iccid,
       MMImsAccess  access,
       gboolean     desired)
{
    g_autoptr(GError) error = NULL;

    g_assert_true (mm_ims_settings_store_desired (root, iccid, access, desired, NULL, &error));
    g_assert_no_error (error);
}

static void
test_store (void)
{
    const gchar       *root = g_get_user_data_dir (); /* of this test only */
    g_autofree gchar  *path = g_strconcat (root, MM_IMS_STORE_FILE, NULL);
    g_autofree gchar  *directory = g_path_get_dirname (path);
    g_autofree gchar  *contents = NULL;
    g_autofree gchar  *before = NULL;
    g_autofree gchar  *hash = NULL;
    g_autoptr(GError)  error = NULL;
    gboolean           desired[MM_IMS_ACCESS_N];
    GStatBuf           st;

    /* off at first; nothing is written for that */
    check_desired (root, ICCID_A, FALSE, FALSE);
    store (root, ICCID_A, MM_IMS_ACCESS_LTE, FALSE);
    g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));

    store (root, ICCID_A, MM_IMS_ACCESS_LTE, TRUE);
    check_desired (root, ICCID_A, TRUE, FALSE);
    check_desired (root, ICCID_B, FALSE, FALSE);
    store (root, ICCID_B, MM_IMS_ACCESS_WLAN, TRUE);
    check_desired (root, ICCID_A, TRUE, FALSE);
    check_desired (root, ICCID_B, FALSE, TRUE);

    /* only for root, and no trace of the card: neither its identifier nor a plain hash */
    g_assert_cmpint (g_stat (path, &st), ==, 0);
    g_assert_cmpint (st.st_mode & 0777, ==, 0600);
    g_assert_cmpint (g_stat (directory, &st), ==, 0);
    g_assert_cmpint (st.st_mode & 0777, ==, 0700);
    g_assert_true (g_file_get_contents (path, &contents, NULL, NULL));
    hash = g_compute_checksum_for_string (G_CHECKSUM_SHA256, ICCID_A, -1);
    g_assert_null (strstr (contents, ICCID_A));
    g_assert_null (strstr (contents, hash));

    store (root, ICCID_A, MM_IMS_ACCESS_LTE, FALSE);
    check_desired (root, ICCID_A, FALSE, FALSE);
    check_desired (root, ICCID_B, FALSE, TRUE);

    /* damaged: off, and usable again */
    g_free (write_file (root, MM_IMS_STORE_FILE, "[store]\nkey=12\n", -1));
    check_desired (root, ICCID_B, FALSE, FALSE);
    g_free (write_file (root, MM_IMS_STORE_FILE, "\xff\x00\x01", 3));
    check_desired (root, ICCID_B, FALSE, FALSE);
    store (root, ICCID_B, MM_IMS_ACCESS_LTE, TRUE);
    check_desired (root, ICCID_B, TRUE, FALSE);

    /* another key: another entry */
    g_assert_true (g_file_get_contents (path, &before, NULL, NULL));
    g_assert_cmpstr (contents, !=, before);

    /* not readable: an error, nothing replaced */
    g_unlink (path);
    g_assert_cmpint (g_mkdir (path, 0700), ==, 0);
    g_assert_false (mm_ims_settings_load_desired (root, ICCID_B, desired, NULL, &error));
    g_assert_nonnull (error);
    g_clear_error (&error);
    g_assert_false (mm_ims_settings_store_desired (root, ICCID_B, MM_IMS_ACCESS_LTE, TRUE, NULL, &error));
    g_assert_nonnull (error);
    g_assert_true (g_file_test (path, G_FILE_TEST_IS_DIR));
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);
    g_test_add_func ("/MM/ims-settings/model", test_model);
    g_test_add_func ("/MM/ims-settings/store", test_store);
    return g_test_run ();
}
