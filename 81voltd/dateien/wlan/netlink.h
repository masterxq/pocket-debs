/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Network devices, routes and IPsec in the kernel. All functions log what fails and return FALSE then. */
#ifndef WLAN_NETLINK_H
#define WLAN_NETLINK_H

#include <glib.h>
#include <netinet/in.h>

typedef struct {
	int family;		/* AF_INET, AF_INET6; 0: none */
	guint8 bytes[16];	/* network byte order */
} Address;

gboolean address_equal(const Address *a, const Address *b);

/* A device of the modem on its main one. flags: RMNET_FLAGS_* */
gboolean netlink_add_rmnet(const char *name, const char *parent, guint16 mux_id, guint32 flags);
/* A device whose traffic uses the policies with this identifier and leaves over the parent */
gboolean netlink_add_xfrm(const char *name, int parent, guint32 if_id);
/* It only passes packets on: no IPv6 address of its own, so no router solicitations. Before it is set up */
gboolean netlink_no_addresses(const char *name);
gboolean netlink_set_up(const char *name);
/* No error if there is none */
void netlink_delete_link(const char *name);
/* Packets that leave through the device find a route for IPv6, which is of no use for anything else. */
gboolean netlink_add_route(const char *name, guint32 table);
void netlink_delete_route(const char *name, guint32 table);

/* One direction of an ESP tunnel */
typedef struct {
	Address source;
	Address destination;
	guint32 spi;			/* host byte order */
	const char *encryption;		/* names of the kernel */
	const char *authentication;
	guint32 truncated_bits;		/* of the check value, 0: as usual for it */
	guint8 encryption_key[64];
	guint encryption_length;
	guint8 authentication_key[64];
	guint authentication_length;
	/* ESP in UDP; 0: none */
	guint16 source_port;
	guint16 destination_port;
} EspState;

gboolean netlink_add_state(const EspState *state, guint32 if_id);
void netlink_delete_state(const EspState *state);
/* Everything that goes through the devices with this identifier belongs into the tunnel between the two addresses */
gboolean netlink_set_policies(const Address *local, const Address *remote, guint32 if_id);
void netlink_delete_policies(guint32 if_id);
/* States that somebody has left behind: identifiers from first on, count of them */
void netlink_flush_states(guint32 first, guint32 count);

/* Tells when a network device goes. Free the source with g_source_remove(). */
typedef void (*NetlinkLinkGone)(int ifindex, gpointer data);
guint netlink_watch_links(NetlinkLinkGone gone, gpointer data);

#endif
