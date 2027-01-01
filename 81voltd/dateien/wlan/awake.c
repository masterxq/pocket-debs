// SPDX-License-Identifier: GPL-2.0-or-later

#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <unistd.h>

#include "awake.h"

/* From the first packet of a call until it rings. From there on the call keeps the phone awake. */
#define HOLD_SECS 10

struct awake {
	GCancellable *cancellable;	/* while logind is asked */
	int fd;				/* the inhibitor, -1 without */
	guint timeout_id;
};

static gboolean on_timeout(gpointer data)
{
	Awake *awake = data;

	awake->timeout_id = 0;
	if (awake->cancellable != NULL)
		g_cancellable_cancel(awake->cancellable);
	g_clear_object(&awake->cancellable);
	if (awake->fd >= 0)
		close(awake->fd);
	awake->fd = -1;
	return G_SOURCE_REMOVE;
}

static void on_inhibited(GObject *object, GAsyncResult *result, gpointer data)
{
	g_autoptr(GUnixFDList) fds = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) reply =
		g_dbus_connection_call_with_unix_fd_list_finish(G_DBUS_CONNECTION(object), &fds, result, &error);
	Awake *awake = data;
	gint32 handle;

	/* Then awake may be gone */
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	g_clear_object(&awake->cancellable);
	if (reply != NULL && fds != NULL) {
		g_variant_get(reply, "(h)", &handle);
		awake->fd = g_unix_fd_list_get(fds, handle, &error);
	}
	/* It is refused once the system is on its way to sleep; the next packet wakes it again */
	if (awake->fd < 0)
		g_debug("cannot keep the phone awake: %s", error != NULL ? error->message : "no answer");
}

void awake_hold(Awake *awake)
{
	g_autoptr(GDBusConnection) bus = NULL;

	if (awake->timeout_id != 0)
		g_source_remove(awake->timeout_id);
	awake->timeout_id = g_timeout_add_seconds(HOLD_SECS, on_timeout, awake);
	if (awake->fd >= 0 || awake->cancellable != NULL)
		return;
	bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
	if (bus == NULL)
		return;
	awake->cancellable = g_cancellable_new();
	g_dbus_connection_call_with_unix_fd_list(
		bus, "org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "Inhibit",
		g_variant_new("(ssss)", "sleep", "81voltd-wlan", "The operator has sent something, such as a call", "block"),
		G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, HOLD_SECS * 1000, NULL, awake->cancellable, on_inhibited, awake);
}

Awake *awake_new(void)
{
	Awake *awake = g_new0(Awake, 1);

	awake->fd = -1;
	return awake;
}

void awake_free(Awake *awake)
{
	if (awake == NULL)
		return;
	if (awake->timeout_id != 0)
		g_source_remove(awake->timeout_id);
	on_timeout(awake);
	g_free(awake);
}
