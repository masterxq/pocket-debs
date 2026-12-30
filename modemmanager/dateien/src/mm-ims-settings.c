/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <errno.h>
#include <string.h>
#include <sys/random.h>
#include <glib/gstdio.h>

#include <ModemManager.h>
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-ims-settings.h"
#include "mm-log-object.h"

#define KEY_SIZE     32 /* bytes */
#define STORE_GROUP  "store"
#define STORE_KEY    "key"
#define STORE_HEADER " Voice over IMS wanted for each SIM card, written by ModemManager"

static const gchar *model_keys[MM_IMS_ACCESS_N] = { "IMS_VOLTE", "IMS_VOWIFI" };
static const gchar *store_keys[MM_IMS_ACCESS_N] = { "volte", "vowifi" };

/*****************************************************************************/
/* Phone model */

static gboolean
model_value_parse (const gchar *value,
                   gboolean    *out)
{
    g_auto(GStrv) words = NULL;
    gint          n_words;

    /* takes care of quotes and of a comment at the end */
    if (g_ascii_isspace (value[0]) || !g_shell_parse_argv (value, &n_words, &words, NULL) || n_words != 1)
        return FALSE;
    if (g_str_equal (words[0], "yes"))
        *out = TRUE;
    else if (g_str_equal (words[0], "no"))
        *out = FALSE;
    else
        return FALSE;
    return TRUE;
}

static void
model_file_load (const gchar *path,
                 gboolean     offered[MM_IMS_ACCESS_N],
                 gpointer     log_object)
{
    g_autofree gchar  *contents = NULL;
    g_auto(GStrv)      lines = NULL;
    g_autoptr(GError)  error = NULL;
    guint              i;
    guint              a;

    if (!g_file_get_contents (path, &contents, NULL, &error)) {
        if (!g_error_matches (error, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
            mm_obj_warn (log_object, "no voice over IMS: %s", error->message);
            for (a = 0; a < MM_IMS_ACCESS_N; a++)
                offered[a] = FALSE;
        }
        return;
    }

    lines = g_strsplit (contents, "\n", -1);
    for (i = 0; lines[i]; i++) {
        g_autofree gchar *key = NULL;
        const gchar      *line = g_strchug (lines[i]);
        const gchar      *equals = strchr (line, '=');

        if (line[0] == '#' || !equals)
            continue;
        key = g_strchomp (g_strndup (line, equals - line));
        for (a = 0; a < MM_IMS_ACCESS_N; a++) {
            if (!g_str_equal (key, model_keys[a]))
                continue;
            /* blanks around '=' are no assignment in a shell either */
            if (strlen (key) != (gsize) (equals - line) || !model_value_parse (equals + 1, &offered[a])) {
                mm_obj_warn (log_object, "%s: %s is neither yes nor no: taken as no", path, key);
                offered[a] = FALSE;
            }
        }
    }
}

void
mm_ims_settings_load_model (const gchar *root,
                            gboolean     offered[MM_IMS_ACCESS_N],
                            gpointer     log_object)
{
    g_autofree gchar *file = g_strconcat (root ? root : "", MM_IMS_MODEL_FILE, NULL);
    g_autofree gchar *file_owner = g_strconcat (root ? root : "", MM_IMS_MODEL_FILE_OWNER, NULL);
    guint             a;

    for (a = 0; a < MM_IMS_ACCESS_N; a++)
        offered[a] = FALSE;
    model_file_load (file, offered, log_object);
    model_file_load (file_owner, offered, log_object);
}

/*****************************************************************************/
/* Wish for each SIM card */

static gboolean
store_key_valid (const gchar *key)
{
    guint i;

    for (i = 0; key && g_ascii_isxdigit (key[i]); i++);
    return key && i == 2 * KEY_SIZE && !key[i];
}

/* An empty store if there is no file yet or if it is damaged, NULL if it cannot be read */
static GKeyFile *
store_open (const gchar  *path,
            gpointer      log_object,
            GError      **error)
{
    g_autoptr(GKeyFile)  store = g_key_file_new ();
    g_autofree gchar    *contents = NULL;
    g_autofree gchar    *key = NULL;
    g_autoptr(GError)    inner_error = NULL;
    gsize                length;

    if (!g_file_get_contents (path, &contents, &length, &inner_error)) {
        if (g_error_matches (inner_error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
            return g_steal_pointer (&store);
        g_propagate_error (error, g_steal_pointer (&inner_error));
        return NULL;
    }

    if (g_key_file_load_from_data (store, contents, length, G_KEY_FILE_KEEP_COMMENTS, NULL) &&
        (key = g_key_file_get_string (store, STORE_GROUP, STORE_KEY, NULL)) && store_key_valid (key))
        return g_steal_pointer (&store);

    mm_obj_warn (log_object, "%s is damaged: voice over IMS is off for all SIM cards", path);
    return g_key_file_new ();
}

static gchar *
store_group (GKeyFile    *store,
             const gchar *iccid)
{
    g_autofree gchar *key = NULL;
    g_autofree gchar *id = NULL;

    key = g_key_file_get_string (store, STORE_GROUP, STORE_KEY, NULL);
    if (!key)
        return NULL;
    id = g_compute_hmac_for_string (G_CHECKSUM_SHA256, (const guchar *) key, strlen (key), iccid, -1);
    return g_strconcat ("sim ", id, NULL);
}

static void
store_get (GKeyFile    *store,
           const gchar *group,
           gboolean     desired[MM_IMS_ACCESS_N])
{
    guint a;

    for (a = 0; a < MM_IMS_ACCESS_N; a++)
        desired[a] = group && g_key_file_get_boolean (store, group, store_keys[a], NULL);
}

gboolean
mm_ims_settings_load_desired (const gchar  *root,
                              const gchar  *iccid,
                              gboolean      desired[MM_IMS_ACCESS_N],
                              gpointer      log_object,
                              GError      **error)
{
    g_autofree gchar    *path = g_strconcat (root ? root : "", MM_IMS_STORE_FILE, NULL);
    g_autoptr(GKeyFile)  store = NULL;
    g_autofree gchar    *group = NULL;

    store = store_open (path, log_object, error);
    if (!store)
        return FALSE;
    group = store_group (store, iccid);
    store_get (store, group, desired);
    return TRUE;
}

gboolean
mm_ims_settings_store_desired (const gchar  *root,
                               const gchar  *iccid,
                               MMImsAccess   access,
                               gboolean      desired,
                               gpointer      log_object,
                               GError      **error)
{
    g_autofree gchar    *path = g_strconcat (root ? root : "", MM_IMS_STORE_FILE, NULL);
    g_autofree gchar    *directory = g_path_get_dirname (path);
    g_autoptr(GKeyFile)  store = NULL;
    g_autofree gchar    *group = NULL;
    g_autofree gchar    *contents = NULL;
    gboolean             all[MM_IMS_ACCESS_N];
    gsize                length;
    guint                a;

    store = store_open (path, log_object, error);
    if (!store)
        return FALSE;

    group = store_group (store, iccid);
    store_get (store, group, all);
    if (all[access] == desired)
        return TRUE;
    all[access] = desired;

    if (!group) {
        guint8  key[KEY_SIZE];
        GString *hex = g_string_new (NULL);

        if (getentropy (key, sizeof (key)) < 0) {
            g_set_error (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "no random numbers: %s", g_strerror (errno));
            g_string_free (hex, TRUE);
            return FALSE;
        }
        for (a = 0; a < sizeof (key); a++)
            g_string_append_printf (hex, "%02x", key[a]);
        g_key_file_set_string (store, STORE_GROUP, STORE_KEY, hex->str);
        g_key_file_set_comment (store, NULL, NULL, STORE_HEADER, NULL);
        g_string_free (hex, TRUE);
        group = store_group (store, iccid);
    }
    for (a = 0; a < MM_IMS_ACCESS_N; a++)
        g_key_file_set_boolean (store, group, store_keys[a], all[a]);

    if (g_mkdir_with_parents (directory, 0700) < 0) {
        g_set_error (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "%s: %s", directory, g_strerror (errno));
        return FALSE;
    }
    contents = g_key_file_to_data (store, &length, NULL);
    /* newer than the GLib version ModemManager sticks to */
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    return g_file_set_contents_full (path, contents, (gssize) length,
                                     G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600, error);
    G_GNUC_END_IGNORE_DEPRECATIONS
}
