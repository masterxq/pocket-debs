// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Packets of the modem firmware on their way to the WLAN and back.
 *
 * The firmware uses the addresses of the phone on the WLAN for its own
 * connections (DNS and IKE). So the answers have the phone itself as their
 * destination, and no route could tell them from its own. They are picked at
 * the ingress of the WLAN by the ports the firmware has used before.
 *
 * What goes through the tunnel is passed on between the XFRM interface and the
 * network device of the firmware as it is.
 */
#include <linux/bpf.h>
#include <linux/if_ether.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <stddef.h>
#include <bpf/bpf_endian.h>
#include <bpf/bpf_helpers.h>

#include "path-bpf.h"

#define IKE_NATT_PORT 4500
#define FRAGMENT_OFFSET 0x1fff
#define FRAGMENT_MORE 0x2000

/* ICMP and ICMPv6 */
enum {
	ECHO4_REPLY = 0,
	ECHO4_REQUEST = 8,
	ECHO6_REQUEST = 128,
	ECHO6_REPLY = 129,
};

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, 1024);
	__type(key, struct flow_key);
	__type(value, __u32);		/* network device of the modem */
} flows SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, 256);
	__type(key, struct fragment_key);
	__type(value, __u32);
} fragments SEC(".maps");

/* Tunnels: from one device to the other, in both directions */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 64);
	__type(key, __u32);
	__type(value, __u32);
} peers SEC(".maps");

/* The WLAN: its device, 0 without one, and the addresses in network byte order */
__u32 wlan_ifindex;
__u32 wlan_ipv4;
__u32 wlan_ipv6[4];

/* Tells the service that something has come through a tunnel, but not for each packet of a call */
#define NEWS_INTERVAL_NSECS 2000000000ULL
struct {
	__uint(type, BPF_MAP_TYPE_RINGBUF);
	__uint(max_entries, 4096);
} news SEC(".maps");
__u64 last_news;

/* Largest TCP segments through a tunnel, for IPv6; IPv4 has 20 bytes more */
__u32 tunnel_mss = 1220;

struct packet {
	struct flow_key source, dest;
	__u32 saddr[4], daddr[4];
	__u32 id;		/* of a fragmented packet */
	__u32 l4;		/* offset of the transport header */
	__u32 length;		/* with the IP header */
	__u16 sport;
	__u8 protocol;
	__u8 version;
	__u8 first;		/* has the transport header */
	__u8 more;		/* further fragments follow */
};

static __always_inline int load(struct __sk_buff *skb, __u32 offset, void *to, __u32 size)
{
	return bpf_skb_load_bytes_relative(skb, offset, to, size, BPF_HDR_START_NET);
}

static __always_inline int parse_ip(struct __sk_buff *skb, struct packet *p)
{
	if (skb->protocol == bpf_htons(ETH_P_IP)) {
		struct iphdr ip;
		__u16 frag;

		if (load(skb, 0, &ip, sizeof(ip)) || ip.version != 4 || ip.ihl < 5)
			return -1;
		frag = bpf_ntohs(ip.frag_off);
		p->version = 4;
		p->protocol = ip.protocol;
		p->saddr[0] = ip.saddr;
		p->daddr[0] = ip.daddr;
		p->id = ip.id;
		p->first = !(frag & FRAGMENT_OFFSET);
		p->more = !!(frag & FRAGMENT_MORE);
		p->l4 = ip.ihl * 4;
		p->length = bpf_ntohs(ip.tot_len);
		return 0;
	}

	if (skb->protocol == bpf_htons(ETH_P_IPV6)) {
		struct ipv6hdr ip;

		if (load(skb, 0, &ip, sizeof(ip)) || ip.version != 6)
			return -1;
		p->version = 6;
		p->protocol = ip.nexthdr;
		__builtin_memcpy(p->saddr, &ip.saddr, sizeof(p->saddr));
		__builtin_memcpy(p->daddr, &ip.daddr, sizeof(p->daddr));
		p->first = 1;
		p->l4 = sizeof(ip);
		p->length = bpf_ntohs(ip.payload_len) + sizeof(ip);
		if (ip.nexthdr == IPPROTO_FRAGMENT) {
			struct {
				__u8 nexthdr;
				__u8 reserved;
				__be16 offset;
				__be32 id;
			} frag;

			if (load(skb, sizeof(ip), &frag, sizeof(frag)))
				return -1;
			p->protocol = frag.nexthdr;
			p->id = frag.id;
			p->first = !(bpf_ntohs(frag.offset) & 0xfff8);
			p->more = bpf_ntohs(frag.offset) & 1;
			p->l4 += sizeof(frag);
		}
		return 0;
	}

	return -1;
}

/* Ports, or the identifier of an ICMP echo */
static __always_inline int parse_ports(struct __sk_buff *skb, struct packet *p)
{
	__be16 ports[2];

	p->source.protocol = p->dest.protocol = p->protocol;
	p->source.version = p->dest.version = p->version;

	if (p->protocol == IPPROTO_UDP || p->protocol == IPPROTO_TCP) {
		if (load(skb, p->l4, ports, sizeof(ports)))
			return -1;
		p->source.port = p->sport = ports[0];
		p->dest.port = ports[1];
		return 0;
	}

	if (p->protocol == IPPROTO_ICMP || p->protocol == IPPROTO_ICMPV6) {
		struct {
			__u8 type;
			__u8 code;
			__be16 checksum;
			__be16 id;
		} echo;
		int v4 = p->protocol == IPPROTO_ICMP;

		if (load(skb, p->l4, &echo, sizeof(echo)) ||
		    (echo.type != (v4 ? ECHO4_REQUEST : ECHO6_REQUEST) && echo.type != (v4 ? ECHO4_REPLY : ECHO6_REPLY)))
			return -1;
		p->source.port = p->dest.port = echo.id;
		return 0;
	}

	return -1;
}

static __always_inline int is_wlan_address(const __u32 *addr, __u8 version)
{
	if (version == 4)
		return wlan_ipv4 && addr[0] == wlan_ipv4;
	return (wlan_ipv6[0] | wlan_ipv6[1] | wlan_ipv6[2] | wlan_ipv6[3]) &&
	       addr[0] == wlan_ipv6[0] && addr[1] == wlan_ipv6[1] &&
	       addr[2] == wlan_ipv6[2] && addr[3] == wlan_ipv6[3];
}

/* On the devices of the modem for its own connections over the WLAN */
SEC("tcx/ingress")
int modem_to_wlan(struct __sk_buff *skb)
{
	struct packet p = {};
	__u32 device = skb->ifindex;

	if (parse_ip(skb, &p) || !wlan_ifindex || !is_wlan_address(p.saddr, p.version))
		return TCX_DROP;
	if (p.first) {
		if (parse_ports(skb, &p))
			return TCX_DROP;
		bpf_map_update_elem(&flows, &p.source, &device, BPF_ANY);
	}
	/* The device of the modem has no link layer, bpf_redirect_neigh() wants the room for one */
	if (bpf_skb_change_head(skb, ETH_HLEN, 0))
		return TCX_DROP;
	return bpf_redirect_neigh(wlan_ifindex, NULL, 0, 0);
}

SEC("tcx/ingress")
int wlan_to_modem(struct __sk_buff *skb)
{
	struct fragment_key fragment = {};
	struct packet p = {};
	__u32 *device;

	if (parse_ip(skb, &p) || !is_wlan_address(p.daddr, p.version))
		return TCX_NEXT;

	__builtin_memcpy(fragment.source, p.saddr, sizeof(fragment.source));
	fragment.id = p.id;
	if (!p.first) {
		device = bpf_map_lookup_elem(&fragments, &fragment);
		return device ? bpf_redirect(*device, 0) : TCX_NEXT;
	}

	if (parse_ports(skb, &p))
		return TCX_NEXT;
	device = bpf_map_lookup_elem(&flows, &p.dest);
	if (!device)
		return TCX_NEXT;

	/* ESP comes to the port of IKE as well, for the kernel. IKE has four zero bytes in front (RFC 3948). */
	if (p.protocol == IPPROTO_UDP && p.sport == bpf_htons(IKE_NATT_PORT)) {
		__u32 marker;

		if (load(skb, p.l4 + sizeof(struct udphdr), &marker, sizeof(marker)) || marker)
			return TCX_NEXT;
	}

	if (p.more)
		bpf_map_update_elem(&fragments, &fragment, device, BPF_ANY);
	return bpf_redirect(*device, 0);
}

/* The tunnel takes less than the network at either end expects, and nobody tells the modem when a packet is too large. */
static __always_inline void limit_mss(struct __sk_buff *skb, const struct packet *p)
{
	struct {
		struct tcphdr tcp;
		__u8 kind;
		__u8 length;
		__be16 mss;
	} __attribute__((packed)) head;
	__u32 offset = p->l4;
	__be16 limit;

	if (p->protocol != IPPROTO_TCP || !p->first || skb->len < p->length ||
	    load(skb, p->l4, &head, sizeof(head)) || !head.tcp.syn ||
	    head.tcp.doff < 6 || head.kind != 2 || head.length != 4)
		return;
	limit = bpf_htons(tunnel_mss + (p->version == 4 ? 20 : 0));
	if (bpf_ntohs(head.mss) <= bpf_ntohs(limit))
		return;

	/* There can be a link layer header in front, writing counts from there */
	offset += skb->len - p->length;
	bpf_l4_csum_replace(skb, offset + offsetof(struct tcphdr, check), head.mss, limit, sizeof(limit));
	bpf_skb_store_bytes(skb, offset + sizeof(struct tcphdr) + 2, &limit, sizeof(limit), 0);
}

static __always_inline int pass_on(struct __sk_buff *skb)
{
	__u32 device = skb->ifindex;
	struct packet p = {};
	__u32 *peer;

	peer = bpf_map_lookup_elem(&peers, &device);
	if (!peer || parse_ip(skb, &p))
		return TCX_DROP;
	/* What stays on a link: there is none beyond the other end */
	if (p.version == 6 && ((p.daddr[0] & bpf_htonl(0xffc00000)) == bpf_htonl(0xfe800000) ||
			       (p.daddr[0] & bpf_htonl(0xff000000)) == bpf_htonl(0xff000000)))
		return TCX_DROP;
	limit_mss(skb, &p);
	return bpf_redirect(*peer, 0);
}

/* On the device of the modem */
SEC("tcx/ingress")
int into_tunnel(struct __sk_buff *skb)
{
	return pass_on(skb);
}

/* On the XFRM interface */
SEC("tcx/ingress")
int out_of_tunnel(struct __sk_buff *skb)
{
	__u64 now = bpf_ktime_get_boot_ns();	/* goes on in the system sleep */

	if (now - last_news >= NEWS_INTERVAL_NSECS && !bpf_ringbuf_output(&news, &now, sizeof(now), 0))
		last_news = now;
	return pass_on(skb);
}

char LICENSE[] SEC("license") = "GPL";
