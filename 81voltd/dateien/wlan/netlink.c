// SPDX-License-Identifier: GPL-2.0-or-later

#include <errno.h>
#include <glib-unix.h>
#include <libmnl/libmnl.h>
#include <linux/fib_rules.h>
#include <linux/if_link.h>
#include <linux/rtnetlink.h>
#include <linux/udp.h>
#include <linux/xfrm.h>
#include <net/if.h>
#include <string.h>

#include "netlink.h"

#define MESSAGE_SIZE 4096
/* Before the rules of the main table */
#define RULE_PRIORITY 20000
#define REPLAY_WINDOW 32

gboolean address_equal(const Address *a, const Address *b)
{
	gsize length = a->family == AF_INET ? 4 : 16;

	return a->family == b->family && (a->family == 0 || memcmp(a->bytes, b->bytes, length) == 0);
}

/* Sends a request and waits for the answer of the kernel; callback gets what a dump returns. 0 or -errno */
static int transact(int bus, struct nlmsghdr *message, mnl_cb_t callback, void *data)
{
	char buffer[32768];
	struct mnl_socket *nl;
	unsigned int port;
	int n = -1, result;

	message->nlmsg_seq = 1;
	nl = mnl_socket_open2(bus, SOCK_CLOEXEC);
	if (nl == NULL)
		return -errno;
	if (mnl_socket_bind(nl, 0, MNL_SOCKET_AUTOPID) < 0 ||
	    mnl_socket_sendto(nl, message, message->nlmsg_len) < 0) {
		result = -errno;
		mnl_socket_close(nl);
		return result;
	}
	port = mnl_socket_get_portid(nl);
	do {
		n = mnl_socket_recvfrom(nl, buffer, sizeof(buffer));
		if (n < 0)
			break;
		n = mnl_cb_run(buffer, n, 1, port, callback, data);
	} while (n > MNL_CB_STOP);
	result = n < 0 ? -errno : 0;
	mnl_socket_close(nl);
	explicit_bzero(buffer, sizeof(buffer));
	return result;
}

static gboolean request(int bus, struct nlmsghdr *message, const char *what)
{
	int result = transact(bus, message, NULL, NULL);

	if (result < 0)
		g_warning("cannot %s: %s", what, g_strerror(-result));
	return result == 0;
}

static struct nlmsghdr *start(char *buffer, guint16 type, guint16 flags)
{
	struct nlmsghdr *message = mnl_nlmsg_put_header(buffer);

	message->nlmsg_type = type;
	message->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | flags;
	return message;
}

/* Links */

static struct nlmsghdr *start_link(char *buffer, guint16 flags, const char *name, int parent)
{
	struct nlmsghdr *message = start(buffer, RTM_NEWLINK, flags);
	struct ifinfomsg *info = mnl_nlmsg_put_extra_header(message, sizeof(*info));

	info->ifi_family = AF_UNSPEC;
	mnl_attr_put_strz(message, IFLA_IFNAME, name);
	if (parent != 0)
		mnl_attr_put_u32(message, IFLA_LINK, parent);
	return message;
}

gboolean netlink_add_rmnet(const char *name, const char *parent, guint16 mux_id, guint32 flags)
{
	struct ifla_rmnet_flags value = { .flags = flags, .mask = ~0u };
	char buffer[MESSAGE_SIZE] = { 0 };
	struct nlattr *info, *data;
	struct nlmsghdr *message;
	int index = if_nametoindex(parent);

	if (index == 0) {
		g_warning("no network device %s", parent);
		return FALSE;
	}
	message = start_link(buffer, NLM_F_CREATE | NLM_F_EXCL, name, index);
	info = mnl_attr_nest_start(message, IFLA_LINKINFO);
	mnl_attr_put_strz(message, IFLA_INFO_KIND, "rmnet");
	data = mnl_attr_nest_start(message, IFLA_INFO_DATA);
	mnl_attr_put_u16(message, IFLA_RMNET_MUX_ID, mux_id);
	mnl_attr_put(message, IFLA_RMNET_FLAGS, sizeof(value), &value);
	mnl_attr_nest_end(message, data);
	mnl_attr_nest_end(message, info);
	return request(NETLINK_ROUTE, message, "add a network device of the modem");
}

gboolean netlink_add_xfrm(const char *name, int parent, guint32 if_id)
{
	char buffer[MESSAGE_SIZE] = { 0 };
	struct nlattr *info, *data;
	struct nlmsghdr *message;

	message = start_link(buffer, NLM_F_CREATE | NLM_F_EXCL, name, 0);
	info = mnl_attr_nest_start(message, IFLA_LINKINFO);
	mnl_attr_put_strz(message, IFLA_INFO_KIND, "xfrm");
	data = mnl_attr_nest_start(message, IFLA_INFO_DATA);
	mnl_attr_put_u32(message, IFLA_XFRM_LINK, parent);
	mnl_attr_put_u32(message, IFLA_XFRM_IF_ID, if_id);
	mnl_attr_nest_end(message, data);
	mnl_attr_nest_end(message, info);
	return request(NETLINK_ROUTE, message, "add the network device of the tunnel");
}

gboolean netlink_no_addresses(const char *name)
{
	char buffer[MESSAGE_SIZE] = { 0 };
	struct nlmsghdr *message = start(buffer, RTM_NEWLINK, 0);
	struct ifinfomsg *info = mnl_nlmsg_put_extra_header(message, sizeof(*info));
	struct nlattr *families, *inet6;

	info->ifi_family = AF_UNSPEC;
	mnl_attr_put_strz(message, IFLA_IFNAME, name);
	families = mnl_attr_nest_start(message, IFLA_AF_SPEC);
	inet6 = mnl_attr_nest_start(message, AF_INET6);
	mnl_attr_put_u8(message, IFLA_INET6_ADDR_GEN_MODE, IN6_ADDR_GEN_MODE_NONE);
	mnl_attr_nest_end(message, inet6);
	mnl_attr_nest_end(message, families);
	return request(NETLINK_ROUTE, message, "set a network device to have no address");
}

gboolean netlink_set_up(const char *name)
{
	char buffer[MESSAGE_SIZE] = { 0 };
	struct nlmsghdr *message = start(buffer, RTM_NEWLINK, 0);
	struct ifinfomsg *info = mnl_nlmsg_put_extra_header(message, sizeof(*info));

	info->ifi_family = AF_UNSPEC;
	info->ifi_flags = info->ifi_change = IFF_UP;
	mnl_attr_put_strz(message, IFLA_IFNAME, name);
	return request(NETLINK_ROUTE, message, "set a network device up");
}

void netlink_delete_link(const char *name)
{
	char buffer[MESSAGE_SIZE] = { 0 };
	struct nlmsghdr *message = start(buffer, RTM_DELLINK, 0);
	struct ifinfomsg *info = mnl_nlmsg_put_extra_header(message, sizeof(*info));

	info->ifi_family = AF_UNSPEC;
	mnl_attr_put_strz(message, IFLA_IFNAME, name);
	transact(NETLINK_ROUTE, message, NULL, NULL);
}

/* Routes */

static struct nlmsghdr *start_rule(char *buffer, guint16 type, guint16 flags, const char *name, guint32 table)
{
	struct nlmsghdr *message = start(buffer, type, flags);
	struct fib_rule_hdr *rule = mnl_nlmsg_put_extra_header(message, sizeof(*rule));

	rule->family = AF_INET6;
	rule->action = FR_ACT_TO_TBL;
	mnl_attr_put_u32(message, FRA_TABLE, table);
	mnl_attr_put_u32(message, FRA_PRIORITY, RULE_PRIORITY);
	mnl_attr_put_strz(message, FRA_OIFNAME, name);
	return message;
}

gboolean netlink_add_route(const char *name, guint32 table)
{
	char buffer[MESSAGE_SIZE] = { 0 };
	struct nlmsghdr *message;
	struct rtmsg *route;

	message = start_rule(buffer, RTM_NEWRULE, NLM_F_CREATE | NLM_F_EXCL, name, table);
	if (!request(NETLINK_ROUTE, message, "add the routing rule of the tunnel"))
		return FALSE;

	memset(buffer, 0, sizeof(buffer));
	message = start(buffer, RTM_NEWROUTE, NLM_F_CREATE | NLM_F_REPLACE);
	route = mnl_nlmsg_put_extra_header(message, sizeof(*route));
	route->rtm_family = AF_INET6;
	route->rtm_protocol = RTPROT_STATIC;
	route->rtm_scope = RT_SCOPE_UNIVERSE;
	route->rtm_type = RTN_UNICAST;
	mnl_attr_put_u32(message, RTA_TABLE, table);
	mnl_attr_put_u32(message, RTA_OIF, if_nametoindex(name));
	return request(NETLINK_ROUTE, message, "add the route of the tunnel");
}

void netlink_delete_route(const char *name, guint32 table)
{
	char buffer[MESSAGE_SIZE] = { 0 };

	/* The route goes with the device */
	transact(NETLINK_ROUTE, start_rule(buffer, RTM_DELRULE, 0, name, table), NULL, NULL);
}

/* IPsec */

static void put_address(xfrm_address_t *to, const Address *from)
{
	memcpy(to, from->bytes, from->family == AF_INET ? 4 : 16);
}

gboolean netlink_add_state(const EspState *state, guint32 if_id)
{
	char buffer[MESSAGE_SIZE] = { 0 };
	struct nlmsghdr *message = start(buffer, XFRM_MSG_NEWSA, NLM_F_CREATE | NLM_F_EXCL);
	struct xfrm_usersa_info *info = mnl_nlmsg_put_extra_header(message, sizeof(*info));
	struct {
		struct xfrm_algo head;
		char key[64];
	} encryption = { 0 };
	struct {
		struct xfrm_algo_auth head;
		char key[64];
	} authentication = { 0 };
	gboolean ok;

	put_address(&info->saddr, &state->source);
	put_address(&info->id.daddr, &state->destination);
	info->id.spi = htonl(state->spi);
	info->id.proto = IPPROTO_ESP;
	info->family = state->source.family;
	info->mode = XFRM_MODE_TUNNEL;
	info->replay_window = REPLAY_WINDOW;
	/* The network behind may drop what tells the size of a packet: let large ones be fragmented. Both IP versions
	 * can be in the tunnel. */
	info->flags = XFRM_STATE_NOPMTUDISC | XFRM_STATE_AF_UNSPEC;
	info->lft.soft_byte_limit = info->lft.hard_byte_limit = XFRM_INF;
	info->lft.soft_packet_limit = info->lft.hard_packet_limit = XFRM_INF;

	g_strlcpy(encryption.head.alg_name, state->encryption, sizeof(encryption.head.alg_name));
	encryption.head.alg_key_len = state->encryption_length * 8;
	memcpy(encryption.key, state->encryption_key, state->encryption_length);
	mnl_attr_put(message, XFRMA_ALG_CRYPT, sizeof(encryption.head) + state->encryption_length, &encryption);

	g_strlcpy(authentication.head.alg_name, state->authentication, sizeof(authentication.head.alg_name));
	authentication.head.alg_key_len = state->authentication_length * 8;
	memcpy(authentication.key, state->authentication_key, state->authentication_length);
	if (state->truncated_bits != 0) {
		authentication.head.alg_trunc_len = state->truncated_bits;
		mnl_attr_put(message, XFRMA_ALG_AUTH_TRUNC, sizeof(authentication.head) + state->authentication_length,
			     &authentication);
	} else {
		struct {
			struct xfrm_algo head;
			char key[64];
		} plain = { 0 };

		memcpy(plain.head.alg_name, authentication.head.alg_name, sizeof(plain.head.alg_name));
		plain.head.alg_key_len = authentication.head.alg_key_len;
		memcpy(plain.key, authentication.key, state->authentication_length);
		mnl_attr_put(message, XFRMA_ALG_AUTH, sizeof(plain.head) + state->authentication_length, &plain);
		explicit_bzero(&plain, sizeof(plain));
	}

	if (state->source_port != 0) {
		struct xfrm_encap_tmpl encapsulation = {
			.encap_type = UDP_ENCAP_ESPINUDP,
			.encap_sport = htons(state->source_port),
			.encap_dport = htons(state->destination_port),
		};

		mnl_attr_put(message, XFRMA_ENCAP, sizeof(encapsulation), &encapsulation);
	}
	mnl_attr_put_u32(message, XFRMA_IF_ID, if_id);

	ok = request(NETLINK_XFRM, message, "add the keys of the tunnel");
	explicit_bzero(&encryption, sizeof(encryption));
	explicit_bzero(&authentication, sizeof(authentication));
	explicit_bzero(buffer, sizeof(buffer));
	return ok;
}

static void delete_state(guint16 family, const xfrm_address_t *destination, guint32 spi)
{
	char buffer[MESSAGE_SIZE] = { 0 };
	struct nlmsghdr *message = start(buffer, XFRM_MSG_DELSA, 0);
	struct xfrm_usersa_id *id = mnl_nlmsg_put_extra_header(message, sizeof(*id));

	id->daddr = *destination;
	id->spi = spi;
	id->family = family;
	id->proto = IPPROTO_ESP;
	transact(NETLINK_XFRM, message, NULL, NULL);
}

void netlink_delete_state(const EspState *state)
{
	xfrm_address_t destination = { 0 };

	put_address(&destination, &state->destination);
	delete_state(state->source.family, &destination, htonl(state->spi));
}

struct left_state {
	guint16 family;
	xfrm_address_t destination;
	guint32 spi;
};

struct flush_context {
	guint32 first;
	guint32 count;
	GArray *found;
};

static int collect_state(const struct nlmsghdr *message, void *data)
{
	struct flush_context *context = data;
	const struct xfrm_usersa_info *info = mnl_nlmsg_get_payload(message);
	const struct nlattr *attribute;

	mnl_attr_for_each(attribute, message, sizeof(*info)) {
		if (mnl_attr_get_type(attribute) == XFRMA_IF_ID &&
		    mnl_attr_get_u32(attribute) - context->first < context->count) {
			struct left_state state = {
				.family = info->family,
				.destination = info->id.daddr,
				.spi = info->id.spi,
			};

			g_array_append_val(context->found, state);
		}
	}
	return MNL_CB_OK;
}

void netlink_flush_states(guint32 first, guint32 count)
{
	g_autoptr(GArray) found = g_array_new(FALSE, FALSE, sizeof(struct left_state));
	struct flush_context context = { first, count, found };
	char buffer[MESSAGE_SIZE] = { 0 };
	struct nlmsghdr *message = start(buffer, XFRM_MSG_GETSA, NLM_F_DUMP);
	guint i;

	message->nlmsg_flags &= ~NLM_F_ACK;
	transact(NETLINK_XFRM, message, collect_state, &context);
	for (i = 0; i < found->len; i++) {
		struct left_state *state = &g_array_index(found, struct left_state, i);

		delete_state(state->family, &state->destination, state->spi);
	}
}

static const guint8 directions[] = { XFRM_POLICY_OUT, XFRM_POLICY_IN };
static const guint16 families[] = { AF_INET, AF_INET6 };

gboolean netlink_set_policies(const Address *local, const Address *remote, guint32 if_id)
{
	guint d, f;

	for (d = 0; d < G_N_ELEMENTS(directions); d++) {
		for (f = 0; f < G_N_ELEMENTS(families); f++) {
			gboolean out = directions[d] == XFRM_POLICY_OUT;
			char buffer[MESSAGE_SIZE] = { 0 };
			struct nlmsghdr *message = start(buffer, XFRM_MSG_UPDPOLICY, NLM_F_CREATE | NLM_F_REPLACE);
			struct xfrm_userpolicy_info *info = mnl_nlmsg_put_extra_header(message, sizeof(*info));
			struct xfrm_user_tmpl template = { 0 };

			info->sel.family = families[f];
			info->dir = directions[d];
			info->action = XFRM_POLICY_ALLOW;
			info->lft.soft_byte_limit = info->lft.hard_byte_limit = XFRM_INF;
			info->lft.soft_packet_limit = info->lft.hard_packet_limit = XFRM_INF;

			put_address(&template.saddr, out ? local : remote);
			put_address(&template.id.daddr, out ? remote : local);
			template.id.proto = IPPROTO_ESP;
			template.family = local->family;
			template.mode = XFRM_MODE_TUNNEL;
			template.aalgos = template.ealgos = template.calgos = ~0u;
			mnl_attr_put(message, XFRMA_TMPL, sizeof(template), &template);
			mnl_attr_put_u32(message, XFRMA_IF_ID, if_id);
			if (!request(NETLINK_XFRM, message, "add the policies of the tunnel"))
				return FALSE;
		}
	}
	return TRUE;
}

void netlink_delete_policies(guint32 if_id)
{
	guint d, f;

	for (d = 0; d < G_N_ELEMENTS(directions); d++) {
		for (f = 0; f < G_N_ELEMENTS(families); f++) {
			char buffer[MESSAGE_SIZE] = { 0 };
			struct nlmsghdr *message = start(buffer, XFRM_MSG_DELPOLICY, 0);
			struct xfrm_userpolicy_id *id = mnl_nlmsg_put_extra_header(message, sizeof(*id));

			id->sel.family = families[f];
			id->dir = directions[d];
			mnl_attr_put_u32(message, XFRMA_IF_ID, if_id);
			transact(NETLINK_XFRM, message, NULL, NULL);
		}
	}
}

/* Links that go */

struct link_watch {
	struct mnl_socket *nl;
	NetlinkLinkGone gone;
	gpointer data;
};

static int on_link_message(const struct nlmsghdr *message, void *data)
{
	const struct ifinfomsg *info = mnl_nlmsg_get_payload(message);
	struct link_watch *watch = data;

	if (message->nlmsg_type == RTM_DELLINK && info->ifi_family == AF_UNSPEC)
		watch->gone(info->ifi_index, watch->data);
	return MNL_CB_OK;
}

static gboolean on_links(gint fd, GIOCondition condition, gpointer data)
{
	struct link_watch *watch = data;
	char buffer[32768];
	ssize_t n;

	n = mnl_socket_recvfrom(watch->nl, buffer, sizeof(buffer));
	if (n > 0)
		mnl_cb_run(buffer, n, 0, 0, on_link_message, watch);
	return G_SOURCE_CONTINUE;
}

static void link_watch_free(gpointer data)
{
	struct link_watch *watch = data;

	mnl_socket_close(watch->nl);
	g_free(watch);
}

guint netlink_watch_links(NetlinkLinkGone gone, gpointer data)
{
	struct link_watch *watch;
	struct mnl_socket *nl;

	nl = mnl_socket_open2(NETLINK_ROUTE, SOCK_CLOEXEC | SOCK_NONBLOCK);
	if (nl == NULL || mnl_socket_bind(nl, RTMGRP_LINK, MNL_SOCKET_AUTOPID) < 0) {
		g_warning("cannot watch the network devices: %s", g_strerror(errno));
		if (nl != NULL)
			mnl_socket_close(nl);
		return 0;
	}
	watch = g_new0(struct link_watch, 1);
	watch->nl = nl;
	watch->gone = gone;
	watch->data = data;
	return g_unix_fd_add_full(G_PRIORITY_DEFAULT, mnl_socket_get_fd(nl), G_IO_IN, on_links, watch, link_watch_free);
}
