// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * 81voltd-wlan: Wi-Fi calling of the modem firmware.
 *
 * The firmware registers at IMS over the WLAN by itself, with the tunnel to
 * the operator, the calls and their sound. The phone tells it about the WLAN
 * and gets its packets there. This runs as long as Wi-Fi calling is switched
 * on for a SIM card in ModemManager; otherwise the modem and the network
 * configuration of the phone are as without this service.
 */

#include <gio/gio.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <locale.h>
#include <string.h>

#include "channels.h"
#include "dsd.h"
#include "network.h"
#include "qmi.h"

#define MM_NAME "org.freedesktop.ModemManager1"
#define MM_PATH "/org/freedesktop/ModemManager1"
#define IMS_INTERFACE "io.github.masterxq.ModemManager1.Modem.Ims"

/* ModemManager comes back after an update; a call goes on meanwhile */
#define MM_AWAY_SECS 60
/* The modem ends its connections over the WLAN when it hears that there is none */
#define LEAVE_SECS 3

struct service {
	GMainLoop *loop;
	guint32 node;
	GDBusObjectManager *manager;
	GPtrArray *paths;		/* of the modem objects with the wish */
	QmiServices *services;
	Network *network;
	WlanInfo wlan;
	Channels *channels;
	Dsd *dsd;
	gboolean wanted;
	gboolean channels_ready;
	guint evaluate_id;
	guint away_id;
	guint leave_id;
	guint retry_id;
	gboolean quitting;
};

static void evaluate(struct service *service);

/* TRUE if a property of the IMS interface has this value */
static gboolean is_property(GDBusObject *object, const char *name, const char *value)
{
	g_autoptr(GDBusInterface) ims = g_dbus_object_get_interface(object, IMS_INTERFACE);
	g_autoptr(GVariant) property = NULL;

	if (ims != NULL)
		property = g_dbus_proxy_get_cached_property(G_DBUS_PROXY(ims), name);
	return property != NULL && g_str_equal(g_variant_get_string(property, NULL), value);
}

/*
 * Whether Wi-Fi calling is on for a SIM card, -1 if that is not known now. A
 * modem object is also made anew when a setting changes. So a missing wish only
 * counts if the object that had it says so.
 */
static int get_wish(struct service *service)
{
	g_autoptr(GPtrArray) paths = g_ptr_array_new_with_free_func(g_free);
	GList *objects = g_dbus_object_manager_get_objects(service->manager), *l;
	gboolean refused = FALSE;

	for (l = objects; l != NULL; l = l->next) {
		const char *path = g_dbus_object_get_object_path(l->data);

		if (is_property(l->data, "VowifiDesired", "no") || is_property(l->data, "VowifiSupported", "no"))
			refused |= g_ptr_array_find_with_equal_func(service->paths, path, g_str_equal, NULL);
		else if (is_property(l->data, "VowifiDesired", "yes"))
			g_ptr_array_add(paths, g_strdup(path));
	}
	g_list_free_full(objects, g_object_unref);

	if (paths->len != 0) {
		g_ptr_array_unref(service->paths);
		service->paths = g_steal_pointer(&paths);
		return TRUE;
	}
	return refused ? FALSE : -1;
}

/* Running */

static void stop(struct service *service)
{
	if (service->leave_id != 0)
		g_source_remove(service->leave_id);
	service->leave_id = 0;
	g_clear_pointer(&service->dsd, dsd_free);
	g_clear_pointer(&service->channels, channels_free);
	service->channels_ready = FALSE;
}

static gboolean on_left(gpointer data)
{
	struct service *service = data;

	service->leave_id = 0;
	g_message("off");
	stop(service);
	if (service->quitting)
		g_main_loop_quit(service->loop);
	else
		evaluate(service);
	return G_SOURCE_REMOVE;
}

static void leave(struct service *service)
{
	const WlanInfo none = { 0 };

	if (service->leave_id != 0)
		return;
	dsd_set_wlan(service->dsd, &none);
	/* What the modem still has to say goodbye to goes over the channels */
	service->leave_id = g_timeout_add_seconds(LEAVE_SECS, on_left, service);
}

static void on_channels_ready(gpointer data)
{
	struct service *service = data;

	service->channels_ready = TRUE;
	dsd_set_wlan(service->dsd, &service->wlan);
}

static gboolean retry(gpointer data)
{
	struct service *service = data;

	service->retry_id = 0;
	evaluate(service);
	return G_SOURCE_REMOVE;
}

static void start(struct service *service)
{
	service->dsd = dsd_new(service->node, qmi_services_get(service->services, QMI_SERVICE_DSD), service->network);
	if (service->dsd != NULL)
		service->channels = channels_new(service->node, service->services, on_channels_ready, service);
	if (service->channels == NULL) {
		stop(service);
		if (service->retry_id == 0)
			service->retry_id = g_timeout_add_seconds(MM_AWAY_SECS, retry, service);
		return;
	}
	g_message("on");
	channels_set_wlan(service->channels, &service->wlan);
}

static gboolean has_services(struct service *service)
{
	return qmi_services_get(service->services, QMI_SERVICE_WDS) != 0 &&
	       qmi_services_get(service->services, QMI_SERVICE_WDA) != 0 &&
	       qmi_services_get(service->services, QMI_SERVICE_DSD) != 0;
}

static void evaluate(struct service *service)
{
	if (service->quitting || service->leave_id != 0)
		return;
	if (service->dsd != NULL && !service->wanted)
		leave(service);
	else if (service->dsd == NULL && service->wanted && has_services(service))
		start(service);
}

/* The modem came or went: nothing it has known before is left */
static void on_services_changed(gpointer data)
{
	struct service *service = data;

	if (service->dsd != NULL && !has_services(service)) {
		g_message("the modem is gone");
		stop(service);
		if (service->quitting)
			g_main_loop_quit(service->loop);
	}
	evaluate(service);
}

static void on_network_changed(const WlanInfo *info, gpointer data)
{
	struct service *service = data;

	g_info("WLAN: %s", info->ifindex == 0 ? "none" : info->internet ? "with internet" : "without internet");
	memcpy(&service->wlan, info, sizeof(service->wlan));
	if (service->leave_id != 0 || service->channels == NULL)
		return;
	channels_set_wlan(service->channels, info);
	if (service->channels_ready)
		dsd_set_wlan(service->dsd, info);
}

/* ModemManager */

static gboolean on_away(gpointer data)
{
	struct service *service = data;

	service->away_id = 0;
	service->wanted = FALSE;
	evaluate(service);
	return G_SOURCE_REMOVE;
}

static gboolean on_manager_settled(gpointer data)
{
	struct service *service = data;
	int wish = get_wish(service);

	service->evaluate_id = 0;
	if (wish == TRUE) {
		if (service->away_id != 0)
			g_source_remove(service->away_id);
		service->away_id = 0;
		service->wanted = TRUE;
		evaluate(service);
	} else if (service->wanted && wish == FALSE) {
		if (service->away_id != 0)
			g_source_remove(service->away_id);
		on_away(service);
	} else if (service->wanted && service->away_id == 0) {
		service->away_id = g_timeout_add_seconds(MM_AWAY_SECS, on_away, service);
	}
	return G_SOURCE_REMOVE;
}

static void on_manager_changed(struct service *service)
{
	if (service->evaluate_id == 0)
		service->evaluate_id = g_timeout_add(200, on_manager_settled, service);
}

static gboolean on_term(gpointer data)
{
	struct service *service = data;

	if (service->quitting)
		return G_SOURCE_CONTINUE;
	service->quitting = TRUE;
	if (service->dsd == NULL)
		g_main_loop_quit(service->loop);
	else
		leave(service);
	return G_SOURCE_CONTINUE;
}

int main(int argc, char **argv)
{
	struct service service = { 0 };
	g_autoptr(GOptionContext) context = g_option_context_new("- Wi-Fi calling of the modem firmware");
	g_autoptr(GError) error = NULL;
	gboolean clean_up = FALSE;
	int node = 0;
	const GOptionEntry options[] = {
		{ "clean-up", 0, 0, G_OPTION_ARG_NONE, &clean_up, "Remove what a crash has left in the kernel, and exit", NULL },
		{ "node", 0, 0, G_OPTION_ARG_INT, &node, "QRTR node of the modem (default: 0)", "NODE" },
		{ NULL }
	};

	setlocale(LC_ALL, "");
	g_option_context_add_main_entries(context, options, NULL);
	if (!g_option_context_parse(context, &argc, &argv, &error)) {
		g_printerr("%s\n", error->message);
		return 2;
	}
	if (clean_up) {
		channels_clean_up();
		return 0;
	}

	service.node = node;
	service.paths = g_ptr_array_new_with_free_func(g_free);
	service.loop = g_main_loop_new(NULL, FALSE);
	service.manager = g_dbus_object_manager_client_new_for_bus_sync(
		G_BUS_TYPE_SYSTEM, G_DBUS_OBJECT_MANAGER_CLIENT_FLAGS_DO_NOT_AUTO_START, MM_NAME, MM_PATH, NULL, NULL,
		NULL, NULL, &error);
	if (service.manager == NULL) {
		g_printerr("no connection to ModemManager: %s\n", error->message);
		return 1;
	}
	service.services = qmi_services_new(service.node, on_services_changed, &service);
	if (service.services == NULL)
		return 1;
	service.network = network_new(on_network_changed, &service);

	g_signal_connect_swapped(service.manager, "object-added", G_CALLBACK(on_manager_changed), &service);
	g_signal_connect_swapped(service.manager, "object-removed", G_CALLBACK(on_manager_changed), &service);
	g_signal_connect_swapped(service.manager, "interface-added", G_CALLBACK(on_manager_changed), &service);
	g_signal_connect_swapped(service.manager, "interface-removed", G_CALLBACK(on_manager_changed), &service);
	g_signal_connect_swapped(service.manager, "interface-proxy-properties-changed", G_CALLBACK(on_manager_changed),
				 &service);
	g_signal_connect_swapped(service.manager, "notify::name-owner", G_CALLBACK(on_manager_changed), &service);
	on_manager_changed(&service);

	g_unix_signal_add(SIGTERM, on_term, &service);
	g_unix_signal_add(SIGINT, on_term, &service);
	g_main_loop_run(service.loop);

	stop(&service);
	network_free(service.network);
	qmi_services_free(service.services);
	g_object_unref(service.manager);
	g_ptr_array_unref(service.paths);
	g_main_loop_unref(service.loop);
	return 0;
}
