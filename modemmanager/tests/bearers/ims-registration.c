
/* Test build only, appended to mm-broadband-modem-mtk-eccci.c by ../calls/build.sh: SIGUSR2 asks every modem object
 * for its IMS registration and logs the result. */

#include <glib-unix.h>

static void
test_ims_registration_ready (MMBroadbandModemMtkEccci *self,
                             GAsyncResult             *res)
{
    static const gchar * const states[] = { "unknown", "no", "yes" };
    g_autoptr(GError)          error = NULL;
    MMMtkEccciIms              registered, voice;
    gboolean                   ok;

    ok = mm_broadband_modem_mtk_eccci_load_ims_registration_finish (self, res, &registered, &voice, &error);
    mm_obj_msg (self, "TEST slot %u: %s, registered %s, voice %s", self->priv->sim, ok ? "ok" : "error",
                states[registered], states[voice]);
}

static gboolean
test_ims_registration_cb (gpointer unused)
{
    GList *l;

    for (l = modem_objects; l; l = g_list_next (l))
        mm_broadband_modem_mtk_eccci_load_ims_registration (l->data, (GAsyncReadyCallback) test_ims_registration_ready, NULL);
    return G_SOURCE_CONTINUE;
}

static void
test_ims_registration (void)
{
    static guint id;

    if (!id)
        id = g_unix_signal_add (SIGUSR2, test_ims_registration_cb, NULL);
}
