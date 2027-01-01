// SPDX-License-Identifier: GPL-2.0-or-later

#include <errno.h>
#include <libmnl/libmnl.h>
#include <linux/genetlink.h>
#include <linux/icmpv6.h>
#include <linux/if_arp.h>
#include <linux/if_ether.h>
#include <linux/nl80211.h>
#include <string.h>

#include "wowlan.h"

#define MESSAGE_SIZE 8192

/* From the type of the Ethernet frame on; without options in the IP header */
#define PATTERN_OFFSET 12
#define MAX_PATTERN (ETH_HLEN + 40 + 24 - PATTERN_OFFSET)
#define ND_NEIGHBOR_SOLICITATION 135
#define MAX_MASK ((MAX_PATTERN + 7) / 8)

struct pattern {
	guint8 bytes[MAX_PATTERN];
	guint8 mask[MAX_MASK];
	guint length;
	guint kind;		/* the byte that tells it from others with the same mask */
};

/* The disconnect trigger was not there before */
static gboolean added_disconnect;

static void set_bytes(struct pattern *pattern, guint offset, const void *bytes, guint length)
{
	guint i;

	for (i = offset - PATTERN_OFFSET; length > 0; i++, length--) {
		pattern->bytes[i] = *(const guint8 *)bytes;
		pattern->mask[i / 8] |= 1 << (i % 8);
		bytes = (const guint8 *)bytes + 1;
	}
}

/* ESP from the other end of the tunnel */
static void make_tunnel_pattern(const WakeSource *source, struct pattern *pattern)
{
	const gboolean v4 = source->source.family == AF_INET;
	const guint8 protocol = source->source_port != 0 ? IPPROTO_UDP : IPPROTO_ESP;
	const guint16 type = htons(v4 ? ETH_P_IP : ETH_P_IPV6), port = htons(source->source_port);

	memset(pattern, 0, sizeof(*pattern));
	pattern->length = ETH_HLEN + (v4 ? 20 : 40) + sizeof(port) - PATTERN_OFFSET;
	pattern->kind = ETH_HLEN + (v4 ? 9 : 6) - PATTERN_OFFSET;
	set_bytes(pattern, 12, &type, sizeof(type));
	set_bytes(pattern, pattern->kind + PATTERN_OFFSET, &protocol, 1);
	set_bytes(pattern, ETH_HLEN + (v4 ? 12 : 8), source->source.bytes, v4 ? 4 : 16);
	if (source->source_port != 0)
		set_bytes(pattern, ETH_HLEN + (v4 ? 20 : 40), &port, sizeof(port));
	else
		pattern->length -= sizeof(port);
}

/* A question for the link layer address of the phone: the router has forgotten it, and keeps a packet of the tunnel back
 * until somebody answers */
static void make_neighbor_pattern(const Address *address, struct pattern *pattern)
{
	const gboolean v4 = address->family == AF_INET;
	const guint16 type = htons(v4 ? ETH_P_ARP : ETH_P_IPV6), request = htons(ARPOP_REQUEST);
	const guint8 protocol = IPPROTO_ICMPV6, solicitation = ND_NEIGHBOR_SOLICITATION;

	memset(pattern, 0, sizeof(*pattern));
	set_bytes(pattern, 12, &type, sizeof(type));
	if (v4) {
		pattern->length = ETH_HLEN + 28 - PATTERN_OFFSET;
		pattern->kind = ETH_HLEN + 7 - PATTERN_OFFSET;
		set_bytes(pattern, ETH_HLEN + 6, &request, sizeof(request));
		set_bytes(pattern, ETH_HLEN + 24, address->bytes, 4);
	} else {
		pattern->length = MAX_PATTERN;
		pattern->kind = ETH_HLEN + 40 - PATTERN_OFFSET;
		set_bytes(pattern, ETH_HLEN + 6, &protocol, 1);
		set_bytes(pattern, ETH_HLEN + 40, &solicitation, 1);
		set_bytes(pattern, ETH_HLEN + 48, address->bytes, 16);
	}
}

/* Ours have the same mask and kind, whatever the address is */
static gboolean is_ours(const struct nlattr *attribute)
{
	const struct nlattr *item, *mask = NULL, *bytes = NULL, *offset = NULL;
	guint i;

	mnl_attr_for_each_nested(item, attribute) {
		switch (mnl_attr_get_type(item)) {
		case NL80211_PKTPAT_MASK:
			mask = item;
			break;
		case NL80211_PKTPAT_PATTERN:
			bytes = item;
			break;
		case NL80211_PKTPAT_OFFSET:
			offset = item;
			break;
		}
	}
	if (mask == NULL || bytes == NULL || offset == NULL || mnl_attr_get_u32(offset) != PATTERN_OFFSET)
		return FALSE;
	for (i = 0; i < 6; i++) {
		const WakeSource source = { .source.family = i & 1 ? AF_INET6 : AF_INET, .source_port = i & 2 ? 4500 : 0 };
		struct pattern ours;

		if (i < 4)
			make_tunnel_pattern(&source, &ours);
		else
			make_neighbor_pattern(&source.source, &ours);
		if (mnl_attr_get_payload_len(bytes) == ours.length &&
		    mnl_attr_get_payload_len(mask) == (ours.length + 7) / 8 &&
		    memcmp(mnl_attr_get_payload(mask), ours.mask, (ours.length + 7) / 8) == 0 &&
		    ((const guint8 *)mnl_attr_get_payload(bytes))[ours.kind] == ours.bytes[ours.kind])
			return TRUE;
	}
	return FALSE;
}

/* Generic netlink */

struct reply {
	guint8 *data;		/* attributes of the message, NULL without an answer */
	gsize length;
};

static int on_reply(const struct nlmsghdr *message, void *data)
{
	const gsize header = sizeof(struct genlmsghdr);
	struct reply *reply = data;

	if (reply != NULL && reply->data == NULL && mnl_nlmsg_get_payload_len(message) > header) {
		reply->length = mnl_nlmsg_get_payload_len(message) - header;
		reply->data = g_memdup2((const guint8 *)mnl_nlmsg_get_payload(message) + header, reply->length);
	}
	return MNL_CB_OK;
}

static struct nlmsghdr *start(char *buffer, guint16 family, guint8 command)
{
	struct nlmsghdr *message = mnl_nlmsg_put_header(buffer);
	struct genlmsghdr *header;

	message->nlmsg_type = family;
	message->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	header = mnl_nlmsg_put_extra_header(message, sizeof(*header));
	header->cmd = command;
	header->version = 1;
	return message;
}

static int transact(struct mnl_socket *nl, struct nlmsghdr *message, struct reply *reply)
{
	char buffer[16384];
	int n;

	message->nlmsg_seq = 1;
	if (mnl_socket_sendto(nl, message, message->nlmsg_len) < 0)
		return -errno;
	do {
		n = mnl_socket_recvfrom(nl, buffer, sizeof(buffer));
		if (n < 0)
			return -errno;
		n = mnl_cb_run(buffer, n, 1, mnl_socket_get_portid(nl), on_reply, reply);
	} while (n > MNL_CB_STOP);
	return n < 0 ? -errno : 0;
}

static const struct nlattr *find(const void *data, gsize length, guint16 type)
{
	const struct nlattr *item = data;

	while (data != NULL && mnl_attr_ok(item, (const char *)data + length - (const char *)item)) {
		if (mnl_attr_get_type(item) == type)
			return item;
		item = mnl_attr_next(item);
	}
	return NULL;
}

static guint16 find_family(struct mnl_socket *nl)
{
	g_autofree guint8 *data = NULL;
	char buffer[MESSAGE_SIZE] = { 0 };
	struct reply reply = { 0 };
	const struct nlattr *id;
	struct nlmsghdr *message = start(buffer, GENL_ID_CTRL, CTRL_CMD_GETFAMILY);

	mnl_attr_put_strz(message, CTRL_ATTR_FAMILY_NAME, NL80211_GENL_NAME);
	if (transact(nl, message, &reply) < 0)
		return 0;
	data = reply.data;
	id = find(reply.data, reply.length, CTRL_ATTR_FAMILY_ID);
	return id != NULL ? mnl_attr_get_u16(id) : 0;
}

static void put_pattern(struct nlmsghdr *message, guint number, const struct pattern *pattern)
{
	struct nlattr *nest = mnl_attr_nest_start(message, number);

	mnl_attr_put(message, NL80211_PKTPAT_MASK, (pattern->length + 7) / 8, pattern->mask);
	mnl_attr_put(message, NL80211_PKTPAT_PATTERN, pattern->length, pattern->bytes);
	mnl_attr_put_u32(message, NL80211_PKTPAT_OFFSET, PATTERN_OFFSET);
	mnl_attr_nest_end(message, nest);
}

static int set_sources(struct mnl_socket *nl, int ifindex, const WakeSource *sources, guint n)
{
	g_autofree guint8 *data = NULL;
	const struct nlattr *triggers, *patterns = NULL, *item;
	char question[MESSAGE_SIZE] = { 0 }, buffer[MESSAGE_SIZE] = { 0 };
	gboolean any = FALSE, disconnect = FALSE, had_ours = FALSE;
	struct nlattr *out, *list = NULL;
	struct nlmsghdr *message;
	struct reply reply = { 0 };
	guint16 family = find_family(nl);
	guint i, k, number = 0, kept = 0;
	int result;

	if (family == 0)
		return -ENOENT;
	message = start(question, family, NL80211_CMD_GET_WOWLAN);
	mnl_attr_put_u32(message, NL80211_ATTR_IFINDEX, ifindex);
	result = transact(nl, message, &reply);
	data = reply.data;
	if (result < 0)
		return result;

	message = start(buffer, family, NL80211_CMD_SET_WOWLAN);
	mnl_attr_put_u32(message, NL80211_ATTR_IFINDEX, ifindex);
	out = mnl_attr_nest_start(message, NL80211_ATTR_WOWLAN_TRIGGERS);
	triggers = find(reply.data, reply.length, NL80211_ATTR_WOWLAN_TRIGGERS);
	if (triggers != NULL) {
		mnl_attr_for_each_nested(item, triggers) {
			guint16 type = mnl_attr_get_type(item);

			if (type == NL80211_WOWLAN_TRIG_PKT_PATTERN) {
				patterns = item;
				continue;
			}
			any |= type == NL80211_WOWLAN_TRIG_ANY;
			if (type == NL80211_WOWLAN_TRIG_DISCONNECT) {
				disconnect = TRUE;
				if (n == 0 && added_disconnect)
					continue;
			}
			mnl_attr_put(message, item->nla_type, mnl_attr_get_payload_len(item), mnl_attr_get_payload(item));
			kept++;
		}
	}
	if (patterns != NULL) {
		mnl_attr_for_each_nested(item, patterns)
			had_ours |= is_ours(item);
	}
	/* It wakes at any packet already; or there is nothing to take away */
	if (any || (n == 0 && !had_ours && !(disconnect && added_disconnect)))
		return 0;

	if (n > 0 && !disconnect) {
		mnl_attr_put(message, NL80211_WOWLAN_TRIG_DISCONNECT, 0, NULL);
		added_disconnect = TRUE;
	}
	if (n == 0)
		added_disconnect = FALSE;
	for (i = 0; i < n; i++) {
		struct pattern pattern;

		if (list == NULL)
			list = mnl_attr_nest_start(message, NL80211_WOWLAN_TRIG_PKT_PATTERN);
		make_tunnel_pattern(&sources[i], &pattern);
		put_pattern(message, ++number, &pattern);
		for (k = 0; k < i && !address_equal(&sources[k].destination, &sources[i].destination); k++)
			;
		if (k < i)
			continue;
		make_neighbor_pattern(&sources[i].destination, &pattern);
		put_pattern(message, ++number, &pattern);
	}
	if (patterns != NULL) {
		mnl_attr_for_each_nested(item, patterns) {
			if (is_ours(item))
				continue;
			if (list == NULL)
				list = mnl_attr_nest_start(message, NL80211_WOWLAN_TRIG_PKT_PATTERN);
			mnl_attr_put(message, NLA_F_NESTED | ++number, mnl_attr_get_payload_len(item),
				     mnl_attr_get_payload(item));
		}
	}
	if (list != NULL)
		mnl_attr_nest_end(message, list);
	/* Without triggers: off */
	if (kept + number == 0)
		mnl_attr_nest_cancel(message, out);
	else
		mnl_attr_nest_end(message, out);
	return transact(nl, message, NULL);
}

void wowlan_set_sources(int ifindex, const WakeSource *sources, guint n)
{
	struct mnl_socket *nl = mnl_socket_open2(NETLINK_GENERIC, SOCK_CLOEXEC);
	int result = nl == NULL || mnl_socket_bind(nl, 0, MNL_SOCKET_AUTOPID) < 0 ? -errno
		: set_sources(nl, ifindex, sources, n);

	if (nl != NULL)
		mnl_socket_close(nl);
	if (result < 0 && n > 0)
		g_warning("the phone does not wake for calls over the WLAN: %s", g_strerror(-result));
	else if (result < 0)
		g_debug("cannot reset what wakes over the WLAN: %s", g_strerror(-result));
}
