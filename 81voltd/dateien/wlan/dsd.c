// SPDX-License-Identifier: GPL-2.0-or-later

#include <string.h>

#include "dsd.h"
#include "qmi.h"

#define DSD_WLAN_AVAILABLE 0x20
#define DSD_WLAN_NOT_AVAILABLE 0x21
#define DSD_BIND_SUBSCRIPTION 0x27
#define DSD_SET_DATA_SETTINGS 0x34
#define DSD_REGISTER_INDICATIONS 0x38
#define DSD_WLAN_MEASUREMENT 0x39	/* the modem wants to know the networks around */
#define DSD_WLAN_MEASUREMENT_ANSWER 0x3b
#define DSD_QUALITY_PROFILES 0x3f	/* the profiles whose quality it wants to be told */
#define DSD_NAT_KEEPALIVE 0x41		/* the phone is to keep the NAT mapping of the tunnel open */
#define DSD_NAT_KEEPALIVE_ANSWER 0x42
#define DSD_QUALITY_STATUS 0x43
#define DSD_QUALITY_PROFILE 0x45	/* one profile, with its levels */
#define DSD_WLAN_CAPABILITY 0x53

/* DSD_WLAN_AVAILABLE */
#define TLV_BSSID 0x01
#define TLV_IPV4 0x10
#define TLV_IPV6 0x11
#define TLV_QUALITY 0x12
#define TLV_DNS4_1 0x13
#define TLV_DNS6_1 0x15
#define TLV_SSID 0x1b
#define TLV_FREQUENCY 0x1c
#define TLV_MODE 0x1f
#define TLV_CONNECTION 0x21
#define TLV_DEFAULT_ROUTE 0x24

#define MODE_STATION 2

enum connection {
	CONNECTION_NONE,
	CONNECTION_UP,
	CONNECTION_INTERNET,
};

#define N_SUBSCRIPTIONS 2
#define IPV6_PREFIX 64

/* Profile n is one bit of a mask: 4 to 35 in the upper half, 36 to 42 from bit 3 on */
#define N_PROFILES 43
#define FIRST_DYNAMIC_PROFILE 36

#define QUALITY_GOOD 0
#define QUALITY_POOR 1
#define QUALITY_REASON_LEVEL 1

/* dBm, for profiles that come without levels */
#define DEFAULT_LEVEL -85
/* The modem falls back to LTE when it does not hear anything for longer */
#define QUALITY_INTERVAL_SECS 10

#define ANSWER_FAILED 1

struct profile {
	gboolean wanted;
	gboolean good;
	gint16 enter, leave;
};

struct subscription {
	Dsd *dsd;
	QmiClient *client;
	struct profile profiles[N_PROFILES];
};

struct dsd {
	Network *network;
	struct subscription subscriptions[N_SUBSCRIPTIONS];
	WlanInfo wlan;
	int rssi;		/* 0: not known */
	guint poll_id;
};

static void on_answer(QmiClient *client, int result, const QmiPacket *answer, gpointer data)
{
	guint16 id = GPOINTER_TO_UINT(data);

	if (result == QMI_RESULT_OK)
		return;
	/* It takes a status only for profiles it has asked for */
	if (id == DSD_QUALITY_STATUS)
		g_debug("DSD message 0x%02x: error %d", id, result);
	else
		g_message("DSD message 0x%02x: error %d", id, result);
}

static void tell(struct subscription *subscription, guint16 id, GByteArray *body)
{
	qmi_client_request(subscription->client, id, body, on_answer, GUINT_TO_POINTER((guint)id));
}

/* Quality */

static void send_quality(struct subscription *subscription, guint32 number)
{
	struct profile *profile = &subscription->profiles[number];
	GByteArray *body = g_byte_array_new();
	int rssi = subscription->dsd->rssi;

	/* Without a level it counts as good: the WLAN does carry traffic */
	profile->good = rssi == 0 || rssi >= (profile->good ? profile->leave : profile->enter);
	qmi_add_u32(body, 0x01, number);
	qmi_add_u32(body, 0x10, profile->good ? QUALITY_GOOD : QUALITY_POOR);
	if (!profile->good)
		qmi_add_u32(body, 0x11, QUALITY_REASON_LEVEL);
	tell(subscription, DSD_QUALITY_STATUS, body);
}

static void send_all_qualities(Dsd *dsd)
{
	guint i, n;

	if (dsd->wlan.ifindex == 0)
		return;
	for (i = 0; i < N_SUBSCRIPTIONS; i++) {
		for (n = 0; n < N_PROFILES; n++) {
			if (dsd->subscriptions[i].profiles[n].wanted)
				send_quality(&dsd->subscriptions[i], n);
		}
	}
}

static gboolean has_profiles(Dsd *dsd)
{
	guint i, n;

	for (i = 0; i < N_SUBSCRIPTIONS; i++) {
		for (n = 0; n < N_PROFILES; n++) {
			if (dsd->subscriptions[i].profiles[n].wanted)
				return TRUE;
		}
	}
	return FALSE;
}

static void on_signal(int rssi, gpointer data)
{
	Dsd *dsd = data;

	dsd->rssi = rssi;
	send_all_qualities(dsd);
}

static gboolean poll_quality(gpointer data)
{
	Dsd *dsd = data;

	network_poll_signal(dsd->network, on_signal, dsd);
	return G_SOURCE_CONTINUE;
}

/* Only while the modem wants to know it and there is something to tell */
static void update_poll(Dsd *dsd)
{
	gboolean wanted = dsd->wlan.ifindex != 0 && has_profiles(dsd);

	if (wanted && dsd->poll_id == 0) {
		dsd->poll_id = g_timeout_add_seconds(QUALITY_INTERVAL_SECS, poll_quality, dsd);
		poll_quality(dsd);
	} else if (!wanted && dsd->poll_id != 0) {
		g_source_remove(dsd->poll_id);
		dsd->poll_id = 0;
	}
}

static guint profile_bit(guint number)
{
	return number >= FIRST_DYNAMIC_PROFILE ? number - 33 : number + 28;
}

static void set_profiles(struct subscription *subscription, guint64 mask)
{
	guint n;

	for (n = 4; n < N_PROFILES; n++) {
		struct profile *profile = &subscription->profiles[n];
		gboolean wanted = (mask >> profile_bit(n)) & 1;

		if (wanted && !profile->wanted) {
			profile->enter = profile->leave = DEFAULT_LEVEL;
			profile->good = FALSE;
		}
		profile->wanted = wanted;
	}
}

static void add_profile(struct subscription *subscription, const QmiPacket *packet)
{
	guint16 enter, leave;
	struct profile *profile;
	guint32 number;

	if (!qmi_packet_get_u32(packet, 0x01, &number) || number >= N_PROFILES)
		return;
	profile = &subscription->profiles[number];
	profile->wanted = TRUE;
	profile->good = FALSE;
	profile->enter = profile->leave = DEFAULT_LEVEL;
	if (qmi_packet_get_u16(packet, 0x10, &enter) && qmi_packet_get_u16(packet, 0x11, &leave) &&
	    (gint16)enter < 0 && (gint16)leave < 0) {
		profile->enter = (gint16)enter;
		profile->leave = MIN((gint16)leave, (gint16)enter);
	}
}

/* Indications */

static void on_indication(QmiClient *client, const QmiPacket *packet, gpointer data)
{
	struct subscription *subscription = data;
	Dsd *dsd = subscription->dsd;
	GByteArray *body;
	guint32 number;
	guint64 mask;
	guint8 on;

	switch (packet->id) {
	case DSD_QUALITY_PROFILES:
		if (!qmi_packet_get_u64(packet, 0x01, &mask))
			return;
		set_profiles(subscription, mask);
		break;
	case DSD_QUALITY_PROFILE:
		add_profile(subscription, packet);
		break;
	case DSD_WLAN_MEASUREMENT:
		/* It scans for access points of the provider, which is not needed for calls */
		if (qmi_packet_get_u32(packet, 0x01, &number)) {
			body = g_byte_array_new();
			qmi_add_u32(body, 0x01, number);
			qmi_add_u32(body, 0x02, ANSWER_FAILED);
			tell(subscription, DSD_WLAN_MEASUREMENT_ANSWER, body);
		}
		return;
	case DSD_NAT_KEEPALIVE:
		/* The WLAN driver cannot do that during sleep, so the phone would have to wake up as well: the modem goes
		 * on by itself when it hears that this failed. */
		if (qmi_packet_get_u8(packet, 0x01, &on) && on) {
			body = g_byte_array_new();
			qmi_add_u32(body, 0x01, ANSWER_FAILED);
			tell(subscription, DSD_NAT_KEEPALIVE_ANSWER, body);
		}
		return;
	default:
		return;
	}

	g_info("the modem asks for the quality of the WLAN (SIM %u)", (guint)(subscription - dsd->subscriptions) + 1);
	/* The answer is awaited: do not let it wait for the next measurement */
	send_all_qualities(dsd);
	update_poll(dsd);
}

/* The WLAN */

static void add_ipv4(GByteArray *body, guint8 type, const Address *address)
{
	guint32 value;

	if (address->family == 0)
		return;
	memcpy(&value, address->bytes, sizeof(value));
	qmi_add_u32(body, type, GUINT32_FROM_BE(value));
}

static GByteArray *encode_wlan(const WlanInfo *info, enum connection connection)
{
	GByteArray *body = g_byte_array_new();
	guint8 value[33];
	guint i;

	qmi_add(body, TLV_BSSID, info->bssid, sizeof(info->bssid));
	if (connection != CONNECTION_NONE) {
		add_ipv4(body, TLV_IPV4, &info->ipv4);
		if (info->ipv6.family != 0) {
			memcpy(value, info->ipv6.bytes, 16);
			value[16] = IPV6_PREFIX;
			qmi_add(body, TLV_IPV6, value, 17);
		}
		for (i = 0; i < 2; i++)
			add_ipv4(body, TLV_DNS4_1 + i, &info->dns4[i]);
		for (i = 0; i < 2; i++) {
			if (info->dns6[i].family != 0)
				qmi_add(body, TLV_DNS6_1 + i, info->dns6[i].bytes, 16);
		}
	}
	qmi_add_u32(body, TLV_QUALITY, 1);
	value[0] = info->ssid_length;
	memcpy(value + 1, info->ssid, info->ssid_length);
	qmi_add(body, TLV_SSID, value, 1 + info->ssid_length);
	qmi_add_u16(body, TLV_FREQUENCY, info->frequency);
	qmi_add_u32(body, TLV_MODE, MODE_STATION);
	qmi_add_u32(body, TLV_CONNECTION, connection);
	qmi_add_u8(body, TLV_DEFAULT_ROUTE, connection != CONNECTION_NONE && info->preferred);
	return body;
}

static gboolean same_network(const WlanInfo *a, const WlanInfo *b)
{
	return a->ifindex == b->ifindex && memcmp(a->bssid, b->bssid, sizeof(a->bssid)) == 0 &&
	       address_equal(&a->ipv4, &b->ipv4) && address_equal(&a->ipv6, &b->ipv6);
}

/* The modem takes the WLAN from the first SIM only, for both */
void dsd_set_wlan(Dsd *dsd, const WlanInfo *info)
{
	struct subscription *first = &dsd->subscriptions[0];

	if (info->ifindex == 0) {
		if (dsd->wlan.ifindex != 0) {
			tell(first, DSD_WLAN_AVAILABLE, encode_wlan(&dsd->wlan, CONNECTION_NONE));
			/* Without this one it goes on for a long time */
			tell(first, DSD_WLAN_NOT_AVAILABLE, NULL);
		}
	} else {
		if (!same_network(&dsd->wlan, info) || !info->internet)
			tell(first, DSD_WLAN_AVAILABLE, encode_wlan(info, CONNECTION_UP));
		if (info->internet)
			tell(first, DSD_WLAN_AVAILABLE, encode_wlan(info, CONNECTION_INTERNET));
	}
	memcpy(&dsd->wlan, info, sizeof(dsd->wlan));
	dsd->rssi = 0;
	update_poll(dsd);
}

Dsd *dsd_new(guint32 node, guint32 port, Network *network)
{
	static const guint8 reports[] = { 0x11, 0x12, 0x14, 0x19, 0x1b };
	Dsd *dsd = g_new0(Dsd, 1);
	GByteArray *body;
	guint i, r;

	dsd->network = network;
	for (i = 0; i < N_SUBSCRIPTIONS; i++) {
		struct subscription *subscription = &dsd->subscriptions[i];

		subscription->dsd = dsd;
		subscription->client = qmi_client_new(node, port, on_indication, subscription);
		if (subscription->client == NULL) {
			dsd_free(dsd);
			return NULL;
		}
		body = g_byte_array_new();
		qmi_add_u32(body, 0x01, i + 1);
		tell(subscription, DSD_BIND_SUBSCRIPTION, body);
		body = g_byte_array_new();
		for (r = 0; r < G_N_ELEMENTS(reports); r++) {
			/* The others are for all SIMs, the first one gets them */
			if (i == 0 || reports[r] == 0x12 || reports[r] == 0x14)
				qmi_add_u8(body, reports[r], 1);
		}
		tell(subscription, DSD_REGISTER_INDICATIONS, body);
	}

	/* WLAN is switched on in the settings, and it can do Wi-Fi calling */
	body = g_byte_array_new();
	qmi_add_u8(body, 0x13, 1);
	tell(&dsd->subscriptions[0], DSD_SET_DATA_SETTINGS, body);
	body = g_byte_array_new();
	qmi_add_u64(body, 0x01, 1);
	tell(&dsd->subscriptions[0], DSD_WLAN_CAPABILITY, body);
	return dsd;
}

void dsd_free(Dsd *dsd)
{
	guint i;

	if (dsd == NULL)
		return;
	if (dsd->poll_id != 0)
		g_source_remove(dsd->poll_id);
	network_forget_signal(dsd->network);
	for (i = 0; i < N_SUBSCRIPTIONS; i++)
		qmi_client_free(dsd->subscriptions[i].client);
	g_free(dsd);
}
