// SPDX-License-Identifier: GPL-2.0-or-later

#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <linux/if_link.h>
#include <linux/udp.h>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "awake.h"
#include "channels.h"
#include "netlink.h"
#include "path-bpf.h"
#include "path.skel.h"
#include "wowlan.h"

#define MAIN_DEVICE "rmnet_ipa0"

/* The modem has up to nine at a time. The numbers follow those ModemManager can use for mobile data. */
#define N_CHANNELS 9
#define FIRST_MUX_ID 12
#define DEVICE_NAME "r_rmnet_data%u"
#define TUNNEL_NAME "ims-wlan%u"
#define FIRST_IF_ID 0x494d5300
#define FIRST_TABLE 0x494d5300

/* Without the QMI service that hands out ports one by one the modem takes them from this range. */
#define MODEM_PORTS "32000-36999"
#define RESERVED_PORTS "/proc/sys/net/ipv4/ip_local_reserved_ports"

/* How often to look whether ModemManager has opened the data path, and time for it to finish */
#define DATA_PATH_RETRY_SECS 3
#define REBUILD_DELAY_MSECS 500
/* Packets with the previous keys can still be on their way */
#define OLD_KEYS_SECS 10

#define IKE_NATT_PORT 4500

/* The data port of the IPA */
#define ENDPOINT_EMBEDDED 4
#define ENDPOINT_NUMBER 1

#define WDA_GET_DATA_FORMAT 0x21
#define WDA_TLV_ENDPOINT 0x10
#define WDA_TLV_UPLINK_AGGREGATION 0x12

#define WDS_SET_IP_FAMILY 0x4d
#define WDS_REPORT_REVERSE_CONNECTIONS 0x8d
#define WDS_REVERSE_CONNECTION 0x8e
#define WDS_GET_IPSEC_KEYS 0x8f
#define WDS_REVERSE_CONNECTION_DONE 0x90
#define WDS_BIND_MUX_DATA_PORT 0xa2

/* WDS_BIND_MUX_DATA_PORT */
#define TLV_ENDPOINT 0x10
#define TLV_MUX_ID 0x11
#define TLV_REVERSED 0x12
#define TLV_CLIENT_TYPE 0x13
#define CLIENT_TETHERED 1

/* WDS_REVERSE_CONNECTION */
#define TLV_STATE 0x01
#define TLV_TRANSACTION 0x02
#define TLV_TECHNOLOGY 0x10
#define TECHNOLOGY_DIRECT 0x8020
#define TECHNOLOGY_TUNNEL 0x8021

/* The answer to WDS_GET_IPSEC_KEYS */
#define TLV_SPI_IN 0x10
#define TLV_SPI_OUT 0x11
#define TLV_REMOTE_ADDRESS 0x14
#define TLV_LOCAL_ADDRESS 0x15
#define TLV_AUTHENTICATION 0x16
#define TLV_AUTHENTICATION_KEY_IN 0x17
#define TLV_AUTHENTICATION_KEY_OUT 0x18
#define TLV_ENCRYPTION 0x19
#define TLV_ENCRYPTION_KEY_IN 0x1a
#define TLV_ENCRYPTION_KEY_OUT 0x1b
#define TLV_IN_UDP 0x1d
#define TLV_ENCRYPTION_MODE 0x37
#define TLV_LONG_AUTHENTICATION_KEY_IN 0x38
#define TLV_LONG_AUTHENTICATION_KEY_OUT 0x39
#define TLV_LOCAL_PORT 0x3a

#define ENCRYPTION_MODE_CTR 2

struct algorithm {
	guint32 number;
	const char *name;
	guint32 truncated_bits;
};

static const struct algorithm authentications[] = {
	{ 0x05, "hmac(sha1)", 0 },
	{ 0x06, "hmac(sha256)", 128 },
	{ 0x07, "hmac(md5)", 0 },
	{ 0x0c, "xcbc(aes)", 0 },
	{ 0x14, "hmac(sha384)", 192 },
	{ 0x15, "hmac(sha512)", 256 },
};

static const struct algorithm encryptions[] = {
	{ 0x09, "cbc(des)", 0 },
	{ 0x0a, "cbc(des3_ede)", 0 },
	{ 0x0c, "cbc(aes)", 0 },
	{ 0x13, "cbc(aes)", 0 },
};

struct channel;

/* A channel has one connection for each IP version */
struct connection {
	struct channel *channel;
	int family;
	QmiClient *client;
	gboolean up;
	guint16 technology;
	guint32 transaction;
};

struct channel {
	Channels *channels;
	guint index;
	char device[IFNAMSIZ];
	int ifindex;			/* 0 while there is no device */
	struct connection connections[2];

	struct bpf_link *direct;	/* program for direct connections */

	char tunnel_device[IFNAMSIZ];
	int tunnel_ifindex;		/* 0 without a tunnel */
	struct bpf_link *tunnel_out;
	struct bpf_link *tunnel_in;
	int encapsulation_fd;		/* takes ESP out of UDP, -1 without */
	EspState in, out;		/* without keys */
	EspState old_in;
	guint old_keys_id;
};

struct channels {
	QmiServices *services;
	guint32 node;
	ChannelsReady ready;
	gpointer data;
	WlanInfo wlan;
	QmiClient *wda;
	struct path *path;
	struct bpf_link *from_wlan;
	struct channel channels[N_CHANNELS];
	guint opening;			/* connections the modem has not accepted yet */
	gboolean have_devices;
	guint watch_id;
	guint check_id;
	char *reserved_ports;		/* before, NULL if not changed */
	struct ring_buffer *news;	/* packets out of the tunnels */
	guint news_id;
	Awake *awake;
	int wake_ifindex;		/* the WLAN device that wakes for the tunnels, 0: none */
};

/* The kernel side of a direct connection */

static struct bpf_link *attach(struct bpf_program *program, int ifindex)
{
	struct bpf_link *link = bpf_program__attach_tcx(program, ifindex, NULL);

	if (link == NULL)
		g_warning("cannot attach a program to a network device: %s", g_strerror(errno));
	return link;
}

static void detach(struct bpf_link **link)
{
	if (*link != NULL)
		bpf_link__destroy(*link);
	*link = NULL;
}

static gboolean set_up_direct(struct channel *channel)
{
	if (channel->channels->wlan.ifindex == 0 || channel->channels->from_wlan == NULL)
		return FALSE;
	if (channel->direct == NULL)
		channel->direct = attach(channel->channels->path->progs.modem_to_wlan, channel->ifindex);
	return channel->direct != NULL;
}

/* The kernel side of a tunnel */

static gboolean drop_old_keys(gpointer data)
{
	struct channel *channel = data;

	netlink_delete_state(&channel->old_in);
	channel->old_keys_id = 0;
	return G_SOURCE_REMOVE;
}

static void drop_old_keys_now(struct channel *channel)
{
	if (channel->old_keys_id != 0) {
		g_source_remove(channel->old_keys_id);
		drop_old_keys(channel);
	}
}

static guint32 channel_if_id(const struct channel *channel)
{
	return FIRST_IF_ID + channel->index;
}

/* A packet through a tunnel can be a call, so it has to wake the phone */
static void update_wake(Channels *channels)
{
	WakeSource sources[N_CHANNELS] = { 0 };
	int ifindex = channels->wlan.ifindex;
	guint i, k, n = 0;

	for (i = 0; ifindex != 0 && i < N_CHANNELS; i++) {
		const struct channel *channel = &channels->channels[i];

		if (channel->tunnel_ifindex == 0)
			continue;
		for (k = 0; k < n && !address_equal(&sources[k].source, &channel->in.source); k++)
			;
		if (k < n)
			continue;
		sources[n].source = channel->in.source;
		sources[n].destination = channel->in.destination;
		sources[n++].source_port = channel->in.source_port;
	}
	if (channels->wake_ifindex != 0 && (n == 0 || channels->wake_ifindex != ifindex))
		wowlan_set_sources(channels->wake_ifindex, NULL, 0);
	if (n > 0)
		wowlan_set_sources(ifindex, sources, n);
	channels->wake_ifindex = n > 0 ? ifindex : 0;
}

static void take_down_tunnel(struct channel *channel)
{
	guint32 device;

	if (channel->tunnel_ifindex == 0)
		return;
	detach(&channel->tunnel_in);
	detach(&channel->tunnel_out);
	device = channel->ifindex;
	bpf_map__delete_elem(channel->channels->path->maps.peers, &device, sizeof(device), 0);
	device = channel->tunnel_ifindex;
	bpf_map__delete_elem(channel->channels->path->maps.peers, &device, sizeof(device), 0);

	drop_old_keys_now(channel);
	netlink_delete_state(&channel->in);
	netlink_delete_state(&channel->out);
	netlink_delete_policies(channel_if_id(channel));
	netlink_delete_route(channel->tunnel_device, FIRST_TABLE + channel->index);
	netlink_delete_link(channel->tunnel_device);
	if (channel->encapsulation_fd >= 0)
		close(channel->encapsulation_fd);
	channel->encapsulation_fd = -1;
	channel->tunnel_ifindex = 0;
	update_wake(channel->channels);
}

/* The kernel takes ESP in UDP only through a socket on its port. The modem uses the same port for the tunnels of both SIMs,
 * so these share a socket; which tunnel a packet is for shows its SPI. */
static int share_encapsulation(const Channels *channels, const EspState *in)
{
	guint i;

	for (i = 0; i < N_CHANNELS; i++) {
		const struct channel *channel = &channels->channels[i];

		if (channel->encapsulation_fd >= 0 && channel->in.destination_port == in->destination_port &&
		    address_equal(&channel->in.destination, &in->destination))
			return fcntl(channel->encapsulation_fd, F_DUPFD_CLOEXEC, 0);
	}
	return -1;
}

static int open_encapsulation(const EspState *in, const char *device)
{
	union {
		struct sockaddr any;
		struct sockaddr_in v4;
		struct sockaddr_in6 v6;
	} local = { 0 };
	const int family = in->destination.family, type = UDP_ENCAP_ESPINUDP, on = 1, room = 0;
	socklen_t length;
	int fd;

	local.any.sa_family = family;
	if (family == AF_INET) {
		local.v4.sin_port = htons(in->destination_port);
		memcpy(&local.v4.sin_addr, in->destination.bytes, 4);
		length = sizeof(local.v4);
	} else {
		local.v6.sin6_port = htons(in->destination_port);
		memcpy(&local.v6.sin6_addr, in->destination.bytes, 16);
		length = sizeof(local.v6);
	}

	fd = socket(family, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	/* Nobody reads what is not ESP */
	if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &room, sizeof(room)) < 0 ||
	    (family == AF_INET6 && setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on)) < 0) ||
	    setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, device, strlen(device) + 1) < 0 ||
	    bind(fd, &local.any, length) < 0 ||
	    setsockopt(fd, IPPROTO_UDP, UDP_ENCAP, &type, sizeof(type)) < 0) {
		g_warning("no socket for the tunnel: %s", g_strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	return fd;
}

static gboolean same_path(const EspState *a, const EspState *b)
{
	return address_equal(&a->source, &b->source) && address_equal(&a->destination, &b->destination) &&
	       a->source_port == b->source_port && a->destination_port == b->destination_port;
}

static void forget_keys(EspState *state)
{
	explicit_bzero(state->encryption_key, sizeof(state->encryption_key));
	explicit_bzero(state->authentication_key, sizeof(state->authentication_key));
}

static gboolean set_up_tunnel_device(struct channel *channel, const EspState *in)
{
	Channels *channels = channel->channels;
	guint32 modem = channel->ifindex, tunnel;

	if (!netlink_add_xfrm(channel->tunnel_device, channels->wlan.ifindex, channel_if_id(channel)))
		return FALSE;
	tunnel = channel->tunnel_ifindex = if_nametoindex(channel->tunnel_device);
	if (in->destination_port != 0) {
		channel->encapsulation_fd = share_encapsulation(channels, in);
		if (channel->encapsulation_fd < 0)
			channel->encapsulation_fd = open_encapsulation(in, channels->wlan.name);
		if (channel->encapsulation_fd < 0)
			return FALSE;
	}
	if (!netlink_set_policies(&in->destination, &in->source, channel_if_id(channel)) ||
	    !netlink_no_addresses(channel->tunnel_device) || !netlink_set_up(channel->tunnel_device) ||
	    !netlink_add_route(channel->tunnel_device, FIRST_TABLE + channel->index))
		return FALSE;
	if (bpf_map__update_elem(channels->path->maps.peers, &modem, sizeof(modem), &tunnel, sizeof(tunnel), 0) < 0 ||
	    bpf_map__update_elem(channels->path->maps.peers, &tunnel, sizeof(tunnel), &modem, sizeof(modem), 0) < 0)
		return FALSE;
	channel->tunnel_in = attach(channels->path->progs.out_of_tunnel, tunnel);
	channel->tunnel_out = attach(channels->path->progs.into_tunnel, modem);
	return channel->tunnel_in != NULL && channel->tunnel_out != NULL;
}

/* A new tunnel, new keys for the one there is, or nothing new for the other IP version in it */
static gboolean set_up_tunnel(struct channel *channel, EspState *in, EspState *out)
{
	guint32 if_id = channel_if_id(channel);

	if (channel->channels->wlan.ifindex == 0)
		return FALSE;
	if (channel->tunnel_ifindex != 0 && same_path(&channel->in, in)) {
		if (channel->in.spi == in->spi && channel->out.spi == out->spi)
			return TRUE;
		if (!netlink_add_state(in, if_id))
			return FALSE;
		if (!netlink_add_state(out, if_id)) {
			netlink_delete_state(in);
			return FALSE;
		}
		netlink_delete_state(&channel->out);
		drop_old_keys_now(channel);
		channel->old_in = channel->in;
		channel->old_keys_id = g_timeout_add_seconds(OLD_KEYS_SECS, drop_old_keys, channel);
		g_info("channel %u: new keys", channel->index);
	} else {
		take_down_tunnel(channel);
		if (!set_up_tunnel_device(channel, in) || !netlink_add_state(in, if_id) ||
		    !netlink_add_state(out, if_id)) {
			if (channel->tunnel_ifindex != 0) {
				channel->in = *in;
				channel->out = *out;
				take_down_tunnel(channel);
				forget_keys(&channel->in);
				forget_keys(&channel->out);
			}
			return FALSE;
		}
		g_info("channel %u: tunnel, %s", channel->index, in->destination_port != 0 ? "ESP in UDP" : "ESP");
	}
	channel->in = *in;
	channel->out = *out;
	forget_keys(&channel->in);
	forget_keys(&channel->out);
	update_wake(channel->channels);
	return TRUE;
}

/* Remove what no connection uses any more */
static void update_channel(struct channel *channel)
{
	gboolean direct = FALSE, tunnel = FALSE;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(channel->connections); i++) {
		const struct connection *connection = &channel->connections[i];

		direct |= connection->up && connection->technology == TECHNOLOGY_DIRECT;
		tunnel |= connection->up && connection->technology == TECHNOLOGY_TUNNEL;
	}
	if (!direct)
		detach(&channel->direct);
	if (!tunnel)
		take_down_tunnel(channel);
}

/* Keys */

static gboolean get_address(const QmiPacket *packet, guint8 type, Address *address)
{
	guint32 version;
	gsize length;
	QmiTlv tlv;

	memset(address, 0, sizeof(*address));
	if (!qmi_packet_get(packet, type, &tlv) || !qmi_packet_get_u32(packet, type, &version))
		return FALSE;
	if (version != 4 && version != 6)
		return FALSE;
	address->family = version == 4 ? AF_INET : AF_INET6;
	length = version == 4 ? 4 : 16;
	if (tlv.length < 5 + length || tlv.value[4] < length)
		return FALSE;
	memcpy(address->bytes, tlv.value + 5, length);
	return TRUE;
}

static void reverse_ipv4(Address *address)
{
	guint8 bytes[4];
	guint i;

	memcpy(bytes, address->bytes, sizeof(bytes));
	for (i = 0; i < sizeof(bytes); i++)
		address->bytes[i] = bytes[sizeof(bytes) - 1 - i];
}

/* The modem has got its address from us, so it shows the byte order it uses for IPv4. */
static gboolean check_addresses(const WlanInfo *wlan, Address *local, Address *remote)
{
	if (local->family != remote->family)
		return FALSE;
	if (address_equal(local, &wlan->ipv4) || address_equal(local, &wlan->ipv6))
		return TRUE;
	if (local->family != AF_INET)
		return FALSE;
	reverse_ipv4(local);
	reverse_ipv4(remote);
	return address_equal(local, &wlan->ipv4);
}

static guint get_key(const QmiPacket *packet, guint8 type, guint8 *key, gsize room)
{
	QmiTlv tlv;

	if (!qmi_packet_get(packet, type, &tlv) || tlv.length < 1 || tlv.value[0] == 0 ||
	    tlv.value[0] > tlv.length - 1 || tlv.value[0] > room)
		return 0;
	memcpy(key, tlv.value + 1, tlv.value[0]);
	return tlv.value[0];
}

static gboolean get_authentication_key(const QmiPacket *packet, guint8 long_type, guint8 type, EspState *state)
{
	state->authentication_length = get_key(packet, long_type, state->authentication_key,
					       sizeof(state->authentication_key));
	if (state->authentication_length == 0)
		state->authentication_length = get_key(packet, type, state->authentication_key,
						       sizeof(state->authentication_key));
	return state->authentication_length != 0;
}

static const struct algorithm *find_algorithm(const struct algorithm *list, guint n, const QmiPacket *packet,
					      guint8 type)
{
	guint32 number;
	guint i;

	if (!qmi_packet_get_u32(packet, type, &number))
		return NULL;
	for (i = 0; i < n; i++) {
		if (list[i].number == number)
			return &list[i];
	}
	g_warning("the modem uses an unknown algorithm for the tunnel: field 0x%02x, number %u", type, number);
	return NULL;
}

static gboolean parse_keys(const WlanInfo *wlan, const QmiPacket *packet, EspState *in, EspState *out)
{
	const struct algorithm *encryption, *authentication;
	Address local, remote;
	const char *cipher;
	guint32 mode;
	guint16 port;
	guint8 udp;

	memset(in, 0, sizeof(*in));
	memset(out, 0, sizeof(*out));
	encryption = find_algorithm(encryptions, G_N_ELEMENTS(encryptions), packet, TLV_ENCRYPTION);
	authentication = find_algorithm(authentications, G_N_ELEMENTS(authentications), packet, TLV_AUTHENTICATION);
	if (encryption == NULL || authentication == NULL)
		return FALSE;
	cipher = encryption->name;
	if (g_str_equal(cipher, "cbc(aes)") && qmi_packet_get_u32(packet, TLV_ENCRYPTION_MODE, &mode) &&
	    mode == ENCRYPTION_MODE_CTR)
		cipher = "rfc3686(ctr(aes))";
	in->encryption = out->encryption = cipher;
	in->authentication = out->authentication = authentication->name;
	in->truncated_bits = out->truncated_bits = authentication->truncated_bits;

	if (!get_address(packet, TLV_LOCAL_ADDRESS, &local) || !get_address(packet, TLV_REMOTE_ADDRESS, &remote) ||
	    !check_addresses(wlan, &local, &remote)) {
		g_warning("the tunnel of the modem has not the address of the WLAN");
		return FALSE;
	}
	in->source = out->destination = remote;
	in->destination = out->source = local;

	if (qmi_packet_get_u8(packet, TLV_IN_UDP, &udp) && udp == 1) {
		QmiTlv tlv;

		/* This one is in network byte order */
		if (!qmi_packet_get(packet, TLV_LOCAL_PORT, &tlv) || tlv.length < 2)
			return FALSE;
		port = tlv.value[0] << 8 | tlv.value[1];
		if (port == 0)
			return FALSE;
		in->source_port = out->destination_port = IKE_NATT_PORT;
		in->destination_port = out->source_port = port;
	}

	in->encryption_length = get_key(packet, TLV_ENCRYPTION_KEY_IN, in->encryption_key, sizeof(in->encryption_key));
	out->encryption_length = get_key(packet, TLV_ENCRYPTION_KEY_OUT, out->encryption_key,
					 sizeof(out->encryption_key));
	return qmi_packet_get_u32(packet, TLV_SPI_IN, &in->spi) && qmi_packet_get_u32(packet, TLV_SPI_OUT, &out->spi) &&
	       in->spi != 0 && out->spi != 0 && in->encryption_length != 0 && out->encryption_length != 0 &&
	       get_authentication_key(packet, TLV_LONG_AUTHENTICATION_KEY_IN, TLV_AUTHENTICATION_KEY_IN, in) &&
	       get_authentication_key(packet, TLV_LONG_AUTHENTICATION_KEY_OUT, TLV_AUTHENTICATION_KEY_OUT, out);
}

/* Connections */

/* The modem waits for this before it uses the connection */
static void confirm(struct connection *connection, gboolean success)
{
	GByteArray *body = g_byte_array_new();

	if (!success) {
		g_warning("channel %u: the connection of the modem could not be set up", connection->channel->index);
		connection->up = FALSE;
	}
	qmi_add_u8(body, 0x01, success);
	qmi_add_u32(body, 0x02, connection->transaction);
	qmi_client_request(connection->client, WDS_REVERSE_CONNECTION_DONE, body, NULL, NULL);
}

static void on_keys(QmiClient *client, int result, const QmiPacket *answer, gpointer data)
{
	struct connection *connection = data;
	struct channel *channel = connection->channel;
	gboolean success = FALSE;
	EspState in, out;

	/* It may have gone in the meantime, or the devices with it: then it is asked for again */
	if (!connection->up || connection->technology != TECHNOLOGY_TUNNEL || channel->ifindex == 0)
		return;
	if (result != QMI_RESULT_OK) {
		g_warning("channel %u: no keys from the modem: error %d", channel->index, result);
	} else if (parse_keys(&channel->channels->wlan, answer, &in, &out)) {
		success = set_up_tunnel(channel, &in, &out);
	} else {
		g_warning("channel %u: the keys of the modem are not complete", channel->index);
	}
	explicit_bzero(&in, sizeof(in));
	explicit_bzero(&out, sizeof(out));
	confirm(connection, success);
}

static void set_up_connection(struct connection *connection)
{
	if (connection->technology == TECHNOLOGY_TUNNEL)
		qmi_client_request(connection->client, WDS_GET_IPSEC_KEYS, NULL, on_keys, connection);
	else
		confirm(connection, set_up_direct(connection->channel));
}

static void on_indication(QmiClient *client, const QmiPacket *packet, gpointer data)
{
	struct connection *connection = data;
	struct channel *channel = connection->channel;
	guint32 state, transaction;
	guint16 technology;

	if (packet->id != WDS_REVERSE_CONNECTION || !qmi_packet_get_u32(packet, TLV_STATE, &state) ||
	    !qmi_packet_get_u32(packet, TLV_TRANSACTION, &transaction))
		return;

	connection->transaction = transaction;
	connection->up = state == 1;
	if (connection->up) {
		if (!qmi_packet_get_u16(packet, TLV_TECHNOLOGY, &technology))
			technology = TECHNOLOGY_DIRECT;
		connection->technology = technology;
	}
	g_info("channel %u, IPv%d: %s%s", channel->index, connection->family == AF_INET ? 4 : 6,
	       connection->up ? "up" : "down",
	       !connection->up ? "" : connection->technology == TECHNOLOGY_TUNNEL ? ", through a tunnel" : ", direct");

	update_channel(channel);
	if (connection->up && channel->ifindex != 0)
		set_up_connection(connection);
}

static void check_ready(Channels *channels)
{
	if (!channels->have_devices || channels->opening != 0)
		return;
	g_message("ready for connections of the modem over the WLAN");
	channels->ready(channels->data);
}

static void on_connection_opened(QmiClient *client, int result, const QmiPacket *answer, gpointer data)
{
	struct channel *channel = ((struct connection *)data)->channel;

	if (result != QMI_RESULT_OK)
		g_warning("channel %u: refused by the modem: error %d", channel->index, result);
	channel->channels->opening--;
	check_ready(channel->channels);
}

/* A client for each connection. It has to stay: with it the modem gives the connection up. */
static void open_connection(struct connection *connection)
{
	const guint32 endpoint[] = { GUINT32_TO_LE(ENDPOINT_EMBEDDED), GUINT32_TO_LE(ENDPOINT_NUMBER) };
	struct channel *channel = connection->channel;
	Channels *channels = channel->channels;
	GByteArray *body;

	connection->client = qmi_client_new(channels->node, qmi_services_get(channels->services, QMI_SERVICE_WDS),
					    on_indication, connection);
	if (connection->client == NULL)
		return;

	body = g_byte_array_new();
	qmi_add(body, TLV_ENDPOINT, endpoint, sizeof(endpoint));
	qmi_add_u8(body, TLV_MUX_ID, FIRST_MUX_ID + channel->index);
	qmi_add_u8(body, TLV_REVERSED, 1);
	qmi_add_u32(body, TLV_CLIENT_TYPE, CLIENT_TETHERED);
	qmi_client_request(connection->client, WDS_BIND_MUX_DATA_PORT, body, NULL, NULL);
	body = g_byte_array_new();
	qmi_add_u8(body, 0x01, connection->family == AF_INET ? 4 : 6);
	qmi_client_request(connection->client, WDS_SET_IP_FAMILY, body, NULL, NULL);
	body = g_byte_array_new();
	qmi_add_u8(body, 0x01, 1);
	qmi_client_request(connection->client, WDS_REPORT_REVERSE_CONNECTIONS, body, on_connection_opened, connection);
	channels->opening++;
}

/* Network devices */

static void schedule_check(Channels *channels, guint msecs);

static void remove_devices(Channels *channels)
{
	guint i;

	channels->have_devices = FALSE;
	for (i = 0; i < N_CHANNELS; i++) {
		struct channel *channel = &channels->channels[i];

		if (channel->ifindex == 0)
			continue;
		detach(&channel->direct);
		take_down_tunnel(channel);
		channel->ifindex = 0;
		netlink_delete_link(channel->device);
	}
}

/* The checksums the IPA does. They are for the main device, so they have to be those ModemManager uses. */
static guint32 read_offload(const char *name, guint32 v4, guint32 v5)
{
	g_autofree char *path = g_strdup_printf("/sys/class/net/" MAIN_DEVICE "/device/feature/%s", name);
	g_autofree char *value = NULL;

	if (!g_file_get_contents(path, &value, NULL, NULL)) {
		g_warning("cannot read %s, the checksums of mobile data can be wrong", path);
		return 0;
	}
	return g_str_has_prefix(value, "MAPv4") ? v4 : g_str_has_prefix(value, "MAPv5") ? v5 : 0;
}

static gboolean add_devices(Channels *channels)
{
	guint32 flags = RMNET_FLAGS_INGRESS_DEAGGREGATION;
	guint i, c;

	flags |= read_offload("rx_offload", RMNET_FLAGS_INGRESS_MAP_CKSUMV4, RMNET_FLAGS_INGRESS_MAP_CKSUMV5);
	flags |= read_offload("tx_offload", RMNET_FLAGS_EGRESS_MAP_CKSUMV4, RMNET_FLAGS_EGRESS_MAP_CKSUMV5);

	if (!netlink_set_up(MAIN_DEVICE))
		return FALSE;
	for (i = 0; i < N_CHANNELS; i++) {
		struct channel *channel = &channels->channels[i];

		if (!netlink_add_rmnet(channel->device, MAIN_DEVICE, FIRST_MUX_ID + i, flags))
			return FALSE;
		channel->ifindex = if_nametoindex(channel->device);
		if (!netlink_no_addresses(channel->device) || !netlink_set_up(channel->device))
			return FALSE;
	}
	channels->have_devices = TRUE;

	for (i = 0; i < N_CHANNELS; i++) {
		for (c = 0; c < G_N_ELEMENTS(channels->channels[i].connections); c++) {
			struct connection *connection = &channels->channels[i].connections[c];

			if (connection->client == NULL)
				open_connection(connection);
			else if (connection->up)
				set_up_connection(connection);
		}
	}
	return TRUE;
}

/* ModemManager switches multiplexing on in the modem and the kernel, and removes all network devices before. */
static void on_data_format(QmiClient *client, int result, const QmiPacket *answer, gpointer data)
{
	Channels *channels = data;
	guint32 aggregation = 0;

	if (channels->have_devices)
		return;
	if (result == QMI_RESULT_OK)
		qmi_packet_get_u32(answer, WDA_TLV_UPLINK_AGGREGATION, &aggregation);
	if (aggregation == 0) {
		schedule_check(channels, DATA_PATH_RETRY_SECS * 1000);
		return;
	}
	if (!add_devices(channels)) {
		remove_devices(channels);
		schedule_check(channels, DATA_PATH_RETRY_SECS * 1000);
		return;
	}
	check_ready(channels);
}

static gboolean check_data_path(gpointer data)
{
	const guint32 endpoint[] = { GUINT32_TO_LE(ENDPOINT_EMBEDDED), GUINT32_TO_LE(ENDPOINT_NUMBER) };
	GByteArray *body = g_byte_array_new();
	Channels *channels = data;

	channels->check_id = 0;
	qmi_add(body, WDA_TLV_ENDPOINT, endpoint, sizeof(endpoint));
	qmi_client_request(channels->wda, WDA_GET_DATA_FORMAT, body, on_data_format, channels);
	return G_SOURCE_REMOVE;
}

static void schedule_check(Channels *channels, guint msecs)
{
	if (channels->check_id == 0)
		channels->check_id = g_timeout_add(msecs, check_data_path, channels);
}

static void on_link_gone(int ifindex, gpointer data)
{
	Channels *channels = data;
	guint i;

	for (i = 0; channels->have_devices && i < N_CHANNELS; i++) {
		if (channels->channels[i].ifindex != ifindex)
			continue;
		g_message("the network devices have been removed, setting them up again");
		remove_devices(channels);
		schedule_check(channels, REBUILD_DELAY_MSECS);
	}
}

/* The WLAN */

void channels_set_wlan(Channels *channels, const WlanInfo *info)
{
	gboolean moved = info->ifindex != channels->wlan.ifindex;
	guint i, c;

	if (moved)
		detach(&channels->from_wlan);
	channels->path->bss->wlan_ifindex = 0;
	memcpy(&channels->path->bss->wlan_ipv4, info->ipv4.bytes, sizeof(channels->path->bss->wlan_ipv4));
	memcpy(channels->path->bss->wlan_ipv6, info->ipv6.bytes, sizeof(channels->path->bss->wlan_ipv6));
	channels->path->bss->wlan_ifindex = info->ifindex;
	memcpy(&channels->wlan, info, sizeof(channels->wlan));
	if (moved && info->ifindex != 0)
		channels->from_wlan = attach(channels->path->progs.wlan_to_modem, info->ifindex);
	if (!moved)
		return;

	/* What the modem still has up goes on with the next WLAN; for another address it negotiates new keys by itself */
	for (i = 0; i < N_CHANNELS; i++) {
		struct channel *channel = &channels->channels[i];

		take_down_tunnel(channel);
		for (c = 0; c < G_N_ELEMENTS(channel->connections); c++) {
			if (info->ifindex != 0 && channel->ifindex != 0 && channel->connections[c].up)
				set_up_connection(&channel->connections[c]);
		}
	}
}

/* Ports: no program of the phone may get one of the modem for a connection */

static void reserve_ports(Channels *channels)
{
	g_autofree char *before = NULL, *after = NULL;

	if (!g_file_get_contents(RESERVED_PORTS, &before, NULL, NULL))
		return;
	g_strstrip(before);
	if (strstr(before, MODEM_PORTS) != NULL)
		return;
	after = before[0] != '\0' ? g_strconcat(before, ",", MODEM_PORTS, NULL) : g_strdup(MODEM_PORTS);
	if (g_file_set_contents_full(RESERVED_PORTS, after, -1, G_FILE_SET_CONTENTS_NONE, 0644, NULL))
		channels->reserved_ports = g_steal_pointer(&before);
	else
		g_warning("cannot reserve the ports of the modem");
}

static int print_libbpf(enum libbpf_print_level level, const char *format, va_list arguments)
{
	if (level == LIBBPF_WARN)
		g_logv(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, format, arguments);
	return 0;
}

/* The phone would be asleep again before the modem reports the call the packet is for */
static int on_news(void *context, void *data, size_t size)
{
	awake_hold(((Channels *)context)->awake);
	return 0;
}

static gboolean read_news(int fd, GIOCondition condition, gpointer data)
{
	ring_buffer__consume(((Channels *)data)->news);
	return G_SOURCE_CONTINUE;
}

Channels *channels_new(guint32 node, QmiServices *services, ChannelsReady ready, gpointer data)
{
	Channels *channels = g_new0(Channels, 1);
	guint i, c;

	channels->services = services;
	channels->node = node;
	channels->ready = ready;
	channels->data = data;
	for (i = 0; i < N_CHANNELS; i++) {
		struct channel *channel = &channels->channels[i];

		channel->channels = channels;
		channel->index = i;
		channel->encapsulation_fd = -1;
		g_snprintf(channel->device, sizeof(channel->device), DEVICE_NAME, i);
		g_snprintf(channel->tunnel_device, sizeof(channel->tunnel_device), TUNNEL_NAME, i);
		for (c = 0; c < G_N_ELEMENTS(channel->connections); c++) {
			channel->connections[c].channel = channel;
			channel->connections[c].family = c == 0 ? AF_INET : AF_INET6;
		}
	}

	libbpf_set_print(print_libbpf);
	channels->path = path__open_and_load();
	if (channels->path == NULL) {
		g_warning("cannot load the programs for the packets of the modem: %s", g_strerror(errno));
		channels_free(channels);
		return NULL;
	}
	channels->awake = awake_new();
	channels->news = ring_buffer__new(bpf_map__fd(channels->path->maps.news), on_news, channels, NULL);
	if (channels->news == NULL) {
		g_warning("cannot watch the tunnels: %s", g_strerror(errno));
		channels_free(channels);
		return NULL;
	}
	channels->news_id = g_unix_fd_add(ring_buffer__epoll_fd(channels->news), G_IO_IN, read_news, channels);
	channels->wda = qmi_client_new(node, qmi_services_get(services, QMI_SERVICE_WDA), NULL, NULL);
	channels->watch_id = netlink_watch_links(on_link_gone, channels);
	if (channels->wda == NULL || channels->watch_id == 0) {
		channels_free(channels);
		return NULL;
	}
	channels_clean_up();
	reserve_ports(channels);
	check_data_path(channels);
	return channels;
}

void channels_free(Channels *channels)
{
	guint i, c;

	if (channels == NULL)
		return;
	if (channels->watch_id != 0)
		g_source_remove(channels->watch_id);
	if (channels->check_id != 0)
		g_source_remove(channels->check_id);
	if (channels->news_id != 0)
		g_source_remove(channels->news_id);
	ring_buffer__free(channels->news);
	awake_free(channels->awake);
	qmi_client_free(channels->wda);
	for (i = 0; i < N_CHANNELS; i++) {
		for (c = 0; c < G_N_ELEMENTS(channels->channels[i].connections); c++)
			qmi_client_free(channels->channels[i].connections[c].client);
	}
	if (channels->path != NULL) {
		remove_devices(channels);
		detach(&channels->from_wlan);
		path__destroy(channels->path);
	}
	if (channels->reserved_ports != NULL) {
		g_autofree char *now = NULL;
		g_autofree char *ours = channels->reserved_ports[0] != '\0'
			? g_strconcat(channels->reserved_ports, ",", MODEM_PORTS, NULL) : g_strdup(MODEM_PORTS);

		/* Not if somebody has set something else since */
		if (g_file_get_contents(RESERVED_PORTS, &now, NULL, NULL) && g_str_equal(g_strstrip(now), ours))
			g_file_set_contents_full(RESERVED_PORTS,
						 channels->reserved_ports[0] != '\0' ? channels->reserved_ports : "\n",
						 -1, G_FILE_SET_CONTENTS_NONE, 0644, NULL);
		g_free(channels->reserved_ports);
	}
	g_free(channels);
}

void channels_clean_up(void)
{
	guint i;

	for (i = 0; i < N_CHANNELS; i++) {
		char name[IFNAMSIZ];

		g_snprintf(name, sizeof(name), TUNNEL_NAME, i);
		netlink_delete_policies(FIRST_IF_ID + i);
		netlink_delete_route(name, FIRST_TABLE + i);
		netlink_delete_link(name);
		g_snprintf(name, sizeof(name), DEVICE_NAME, i);
		netlink_delete_link(name);
	}
	netlink_flush_states(FIRST_IF_ID, N_CHANNELS);
}
