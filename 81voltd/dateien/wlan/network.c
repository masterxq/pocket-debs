// SPDX-License-Identifier: GPL-2.0-or-later

#include <NetworkManager.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>

#include "network.h"

#define WPA_NAME "fi.w1.wpa_supplicant1"
#define WPA_PATH "/fi/w1/wpa_supplicant1"
#define WPA_INTERFACE WPA_NAME ".Interface"
/* Several properties change one after the other when a connection comes up */
#define SETTLE_MSECS 200

struct network {
	NMClient *client;
	GCancellable *cancellable;
	NetworkChanged changed;
	gpointer data;
	WlanInfo info;
	gboolean told;
	guint refresh_id;
	GPtrArray *watched;	/* objects with our signal handlers */

	GDBusConnection *bus;
	char *supplicant_path;	/* of the interface */
	char supplicant_name[IFNAMSIZ];
	NetworkSignal signal;
	gpointer signal_data;
	gboolean signal_busy;
};

static void schedule_refresh(Network *network);

static gboolean parse_address(const char *text, int family, Address *address)
{
	memset(address, 0, sizeof(*address));
	if (text == NULL || inet_pton(family, text, address->bytes) != 1)
		return FALSE;
	address->family = family;
	return TRUE;
}

/* The first global address, else a unique local one: that can still have a way out through a translation */
static void read_address(NMIPConfig *config, int family, Address *address)
{
	GPtrArray *addresses = config != NULL ? nm_ip_config_get_addresses(config) : NULL;
	guint i;

	memset(address, 0, sizeof(*address));
	for (i = 0; addresses != NULL && i < addresses->len; i++) {
		Address found;

		if (!parse_address(nm_ip_address_get_address(addresses->pdata[i]), family, &found))
			continue;
		if (family == AF_INET6 && found.bytes[0] == 0xfe && (found.bytes[1] & 0xc0) == 0x80)
			continue;
		if (family == AF_INET6 && (found.bytes[0] & 0xfe) == 0xfc) {
			if (address->family == 0)
				*address = found;
			continue;
		}
		*address = found;
		return;
	}
}

static void read_dns(NMIPConfig *config, int family, Address dns[2])
{
	const char *const *servers = config != NULL ? nm_ip_config_get_nameservers(config) : NULL;
	guint i, n = 0;

	memset(dns, 0, 2 * sizeof(*dns));
	for (i = 0; servers != NULL && servers[i] != NULL && n < 2; i++) {
		/* A link local one is of no use for the modem, which has no such link */
		if (parse_address(servers[i], family, &dns[n]) &&
		    !(family == AF_INET6 && dns[n].bytes[0] == 0xfe && (dns[n].bytes[1] & 0xc0) == 0x80))
			n++;
		else
			memset(&dns[n], 0, sizeof(dns[n]));
	}
}

static void watch(Network *network, gpointer object, const char *signal)
{
	if (object == NULL)
		return;
	g_signal_connect_swapped(object, signal, G_CALLBACK(schedule_refresh), network);
	g_ptr_array_add(network->watched, g_object_ref(object));
}

static void unwatch_all(Network *network)
{
	guint i;

	for (i = 0; i < network->watched->len; i++)
		g_signal_handlers_disconnect_by_data(network->watched->pdata[i], network);
	g_ptr_array_set_size(network->watched, 0);
}

static gboolean has_internet(NMClient *client, NMDevice *device)
{
	NMConnectivityState v4 = nm_device_get_connectivity(device, AF_INET);
	NMConnectivityState v6 = nm_device_get_connectivity(device, AF_INET6);

	/* Unknown if NetworkManager does not check */
	return v4 == NM_CONNECTIVITY_UNKNOWN || v4 == NM_CONNECTIVITY_FULL || v6 == NM_CONNECTIVITY_FULL;
}

static gboolean read_wlan(Network *network, NMDevice *device, WlanInfo *info)
{
	NMDeviceWifi *wifi = NM_DEVICE_WIFI(device);
	NMActiveConnection *active = nm_device_get_active_connection(device);
	NMAccessPoint *ap = nm_device_wifi_get_active_access_point(wifi);
	NMIPConfig *ip4 = nm_device_get_ip4_config(device), *ip6 = nm_device_get_ip6_config(device);
	guint bssid[6];
	GBytes *ssid;
	guint i;

	watch(network, device, "notify");
	watch(network, ap, "notify::bssid");
	watch(network, ip4, "notify");
	watch(network, ip6, "notify");

	if (nm_device_wifi_get_mode(wifi) != NM_802_11_MODE_INFRA || active == NULL || ap == NULL ||
	    nm_device_get_state(device) != NM_DEVICE_STATE_ACTIVATED)
		return FALSE;

	memset(info, 0, sizeof(*info));
	read_address(ip4, AF_INET, &info->ipv4);
	read_address(ip6, AF_INET6, &info->ipv6);
	if (info->ipv4.family == 0 && info->ipv6.family == 0)
		return FALSE;
	read_dns(ip4, AF_INET, info->dns4);
	read_dns(ip6, AF_INET6, info->dns6);

	if (nm_access_point_get_bssid(ap) == NULL ||
	    sscanf(nm_access_point_get_bssid(ap), "%x:%x:%x:%x:%x:%x", &bssid[0], &bssid[1], &bssid[2], &bssid[3],
		   &bssid[4], &bssid[5]) != 6)
		return FALSE;
	for (i = 0; i < G_N_ELEMENTS(bssid); i++)
		info->bssid[i] = bssid[i];
	ssid = nm_access_point_get_ssid(ap);
	if (ssid != NULL) {
		info->ssid_length = MIN(g_bytes_get_size(ssid), sizeof(info->ssid));
		memcpy(info->ssid, g_bytes_get_data(ssid, NULL), info->ssid_length);
	}
	info->frequency = nm_access_point_get_frequency(ap);

	g_strlcpy(info->name, nm_device_get_ip_iface(device), sizeof(info->name));
	info->ifindex = if_nametoindex(info->name);
	info->internet = has_internet(network->client, device);
	info->preferred = nm_active_connection_get_default(active) || nm_active_connection_get_default6(active);
	return info->ifindex != 0;
}

static gboolean refresh(gpointer data)
{
	Network *network = data;
	const GPtrArray *devices = nm_client_get_devices(network->client);
	WlanInfo info, found;
	guint i;

	network->refresh_id = 0;
	unwatch_all(network);
	memset(&info, 0, sizeof(info));
	for (i = 0; i < devices->len; i++) {
		if (NM_IS_DEVICE_WIFI(devices->pdata[i]) && read_wlan(network, devices->pdata[i], &found) &&
		    info.ifindex == 0)
			memcpy(&info, &found, sizeof(info));
	}

	if (network->told && memcmp(&info, &network->info, sizeof(info)) == 0)
		return G_SOURCE_REMOVE;
	network->told = TRUE;
	memcpy(&network->info, &info, sizeof(info));
	network->changed(&network->info, network->data);
	return G_SOURCE_REMOVE;
}

static void schedule_refresh(Network *network)
{
	if (network->refresh_id == 0)
		network->refresh_id = g_timeout_add(SETTLE_MSECS, refresh, network);
}

static void on_client(GObject *object, GAsyncResult *result, gpointer data)
{
	g_autoptr(GError) error = NULL;
	NMClient *client = nm_client_new_finish(result, &error);
	Network *network = data;

	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	if (client == NULL) {
		g_warning("no connection to NetworkManager: %s", error->message);
		return;
	}
	network->client = client;
	network->bus = g_object_ref(nm_client_get_dbus_connection(client));
	/* Also covers the end and the start of NetworkManager: then the devices go and come */
	g_signal_connect_swapped(client, "device-added", G_CALLBACK(schedule_refresh), network);
	g_signal_connect_swapped(client, "device-removed", G_CALLBACK(schedule_refresh), network);
	g_signal_connect_swapped(client, "notify::" NM_CLIENT_PRIMARY_CONNECTION, G_CALLBACK(schedule_refresh), network);
	refresh(network);
}

Network *network_new(NetworkChanged changed, gpointer data)
{
	Network *network = g_new0(Network, 1);

	network->changed = changed;
	network->data = data;
	network->watched = g_ptr_array_new_with_free_func(g_object_unref);
	network->cancellable = g_cancellable_new();
	nm_client_new_async(network->cancellable, on_client, network);
	return network;
}

void network_free(Network *network)
{
	if (network == NULL)
		return;
	g_cancellable_cancel(network->cancellable);
	g_object_unref(network->cancellable);
	if (network->refresh_id != 0)
		g_source_remove(network->refresh_id);
	unwatch_all(network);
	g_ptr_array_unref(network->watched);
	if (network->client != NULL)
		g_signal_handlers_disconnect_by_data(network->client, network);
	g_clear_object(&network->client);
	g_clear_object(&network->bus);
	g_free(network->supplicant_path);
	g_free(network);
}

/* Signal */

static void on_signal(GObject *object, GAsyncResult *result, gpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(object), result, &error);
	g_autoptr(GVariant) values = NULL;
	Network *network = data;
	gint32 rssi;

	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	network->signal_busy = FALSE;
	if (reply == NULL) {
		/* It may have started anew, with another path */
		g_clear_pointer(&network->supplicant_path, g_free);
		return;
	}
	g_variant_get(reply, "(v)", &values);
	if (network->signal != NULL && g_variant_is_of_type(values, G_VARIANT_TYPE_VARDICT) &&
	    g_variant_lookup(values, "rssi", "i", &rssi))
		network->signal(rssi, network->signal_data);
}

static void ask_signal(Network *network)
{
	g_dbus_connection_call(network->bus, WPA_NAME, network->supplicant_path, WPA_INTERFACE, "SignalPoll", NULL,
			       G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 5000, network->cancellable,
			       on_signal, network);
}

static void on_supplicant_path(GObject *object, GAsyncResult *result, gpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(object), result, &error);
	Network *network = data;

	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	if (reply == NULL) {
		network->signal_busy = FALSE;
		g_info("wpa_supplicant does not know the WLAN device: %s", error->message);
		return;
	}
	g_free(network->supplicant_path);
	g_variant_get(reply, "(o)", &network->supplicant_path);
	ask_signal(network);
}

void network_poll_signal(Network *network, NetworkSignal signal, gpointer data)
{
	if (network->bus == NULL || network->info.ifindex == 0 || network->signal_busy)
		return;
	network->signal = signal;
	network->signal_data = data;
	network->signal_busy = TRUE;
	if (network->supplicant_path != NULL && strcmp(network->supplicant_name, network->info.name) == 0) {
		ask_signal(network);
		return;
	}
	g_strlcpy(network->supplicant_name, network->info.name, sizeof(network->supplicant_name));
	g_dbus_connection_call(network->bus, WPA_NAME, WPA_PATH, WPA_NAME, "GetInterface",
			       g_variant_new("(s)", network->info.name), G_VARIANT_TYPE("(o)"),
			       G_DBUS_CALL_FLAGS_NO_AUTO_START, 5000, network->cancellable, on_supplicant_path, network);
}

void network_forget_signal(Network *network)
{
	network->signal = NULL;
}
