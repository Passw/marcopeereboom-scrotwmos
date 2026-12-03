/*
 * Copyright (c) 2026 Marco Peereboom <marco@peereboom.us>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#ifndef _NET_NL_H_
#define _NET_NL_H_

/*
 * net_nl -- netlink messages built in a buffer and sent to the kernel,
 * no library: nftables' batches (net_nat.c), a link's state
 * (nl_link_get), a new bridge and an address (nl_link_bridge,
 * nl_addr_set), a link's neighbours (nl_neigh_dump) and a generic family's
 * id (nl_genl_family).
 */

#include <net/if.h>			/* IFNAMSIZ */

#include <stddef.h>
#include <stdint.h>

struct nlmsghdr;

/* Above ensure's batch, and above a lease's with NAT_HOST_LANS subnets. */
#define NLBUF_MAX	16384

/*
 * A message under construction: a byte buffer, the running length, and
 * the offset of the nlmsghdr being built so its length can be patched
 * when the message is finished.  "over" latches once anything would not
 * fit, so a builder never writes past the buffer and the overflow is
 * caught once at the end rather than checked at every append.
 */
struct nlbuf {
	uint8_t		buf[NLBUF_MAX];
	size_t		len;
	size_t		msg;		/* current nlmsghdr offset */
	int		over;
};

/* Reserve n aligned bytes, zeroed; NULL, and over latched, if they will
 * not fit. */
void	*nl_put(struct nlbuf *b, size_t n);
/*
 * Start a message: its nlmsghdr, then hlen bytes of the family's own
 * header (an nfgenmsg, an ifinfomsg).  nl_msg_end patches its length.
 */
void	 nl_msg(struct nlbuf *b, uint16_t type, uint16_t flags, uint32_t seq,
	    const void *hdr, size_t hlen);
void	 nl_msg_end(struct nlbuf *b);
/* One attribute with a raw payload; a string with its NUL; a u32 in
 * network order. */
void	 nl_attr(struct nlbuf *b, uint16_t type, const void *data,
	    uint16_t dlen);
void	 nl_attr_str(struct nlbuf *b, uint16_t type, const char *s);
void	 nl_attr_be32(struct nlbuf *b, uint16_t type, uint32_t v);
/* A nested attribute: its offset from nl_nest, closed by nl_nest_end. */
size_t	 nl_nest(struct nlbuf *b, uint16_t type);
void	 nl_nest_end(struct nlbuf *b, size_t off);
/*
 * Send the buffer on fd, a netlink socket, and collect want acks: each
 * acked message answers with an NLMSG_ERROR, zero an ack, negative a
 * failure.  Bounded: a poll of 5 s a read, and a read an ack and
 * NL_ACK_READS (net_nl.c) more.
 * 0 when every message was acked; -1 otherwise, errno the kernel's
 * refusal when there was one.
 */
int	 nl_talk(int fd, const struct nlbuf *b, int want);
/*
 * A dump: the request b (NLM_F_DUMP) sent on a new socket of netlink
 * protocol proto, and each message of the answer up to NLMSG_DONE given
 * to fn with arg; fn returns 0, or -1 with errno to stop.  No cap on
 * the reads but a poll of 5 s each: the kernel ends a dump.  0, or -1
 * with errno (the kernel's refusal, fn's, ETIMEDOUT).
 */
int	 nl_dump(int proto, const struct nlbuf *b,
	    int (*fn)(const struct nlmsghdr *, void *), void *arg);
/*
 * A generic netlink family's id by name, asked on fd, a NETLINK_GENERIC
 * socket: the id, or -1.
 */
int	 nl_genl_family(int fd, const char *name);

/*
 * A link as rtnetlink says it (RTM_GETLINK): the net VM has no sysfs,
 * and one message gives one link's name, index and MACs at once.  A
 * MAC is 0 unless the kernel gave exactly NL_LINK_MAC bytes; the
 * permanent one is 0 when the link has none.  Its counters, IFLA_STATS64,
 * counted 1 when the kernel gave them: F5's network top reads them here,
 * as sysfs is not mounted.
 */
#define NL_LINK_MAC	6
struct nl_link {
	int		index;
	char		name[IFNAMSIZ];
	unsigned int	type;			/* ARPHRD_* */
	unsigned int	flags;			/* IFF_* */
	int		master;			/* IFLA_MASTER; 0: none */
	int		link;			/* IFLA_LINK; a veth's peer */
	int		link_nsid;		/* its netns id; -1: this */
	char		kind[16];		/* IFLA_INFO_KIND; "": none */
	int		carrier;		/* -1: absent */
	long		ups;			/* carrier_up_count; -1 */
	uint8_t		own[NL_LINK_MAC];
	uint8_t		perm[NL_LINK_MAC];
	int		counted;		/* IFLA_STATS64 came */
	uint64_t	rx_bytes, rx_pkts, tx_bytes, tx_pkts;
	uint64_t	drops;			/* rx_dropped + tx_dropped */
};

/* One link, by index, or by name when index is 0: 0, or -1 (none). */
int	 nl_link_get(const char *name, int index, struct nl_link *l);
/*
 * One RTM_NEWLINK message h, as a dump or the link group sends it, into
 * l: 0, or -1 when h is no link.
 */
int	 nl_link_parse(const struct nlmsghdr *h, struct nl_link *l);

/*
 * Link index moved into the netns ns, named name there, over the rtnetlink
 * socket fd (RTM_NEWLINK): 0, or -1.
 */
int	 nl_link_move(int fd, int index, int ns, const char *name);
/*
 * A veth pair, name and its peer peer, both in this netns and down, the
 * peer's MAC peer_mac (NULL: the kernel's), over the rtnetlink socket
 * fd; a link of either name refused: 0, or -1.
 */
int	 nl_veth_add(int fd, const char *name, const char *peer,
	    const uint8_t *peer_mac);
/* Link name deleted over fd; a veth takes its peer with it: 0, or -1. */
int	 nl_link_del(int fd, const char *name);
/*
 * The id this netns gives the netns ns (a descriptor of it), asked over
 * a socket of this netns: the id, or -1 when it has given none.  A
 * link's IFLA_LINK_NETNSID is such an id: getting the link gives one.
 */
int	 nl_nsid(int ns);
/*
 * Link index's IFF_* flags in change set as flags has them, the rest
 * left, over the rtnetlink socket fd: 0, or -1.
 */
int	 nl_link_flags(int fd, int index, unsigned int flags,
	    unsigned int change);
/* Link index up, or down, over the rtnetlink socket fd: 0, or -1. */
int	 nl_link_up(int fd, int index, int up);
/*
 * Every frame link from receives sent out of link to, whole, and no
 * further into this host: from's clsact qdisc made again (its filters
 * gone with the old one), an ingress matchall filter on it, its action a
 * mirred egress redirect to to, over the rtnetlink socket fd: 0, or -1.
 */
int	 nl_redirect(int fd, int from, int to);
/*
 * Link index a port of the bridge of index master (0: of none), over the
 * rtnetlink socket fd: 0, or -1.
 */
int	 nl_link_master(int fd, int index, int master);
/*
 * A new bridge name, its MAC mac -- set, so a port's own never replaces
 * it -- over the rtnetlink socket fd: 0, or -1 (EEXIST: one of that
 * name there).
 */
int	 nl_link_bridge(int fd, const char *name,
	    const uint8_t mac[NL_LINK_MAC]);
/*
 * Link index's IPv4 address addr/bits (host order), replacing that
 * address's prefix and scope when it has it, over the rtnetlink socket
 * fd: 0, or -1.
 */
int	 nl_addr_set(int fd, int index, uint32_t addr, int bits);
/*
 * Link index's IPv4 setting conf (IPV4_DEVCONF_*, linux/ip.h, its
 * net.ipv4.conf sysctl) to value, over the rtnetlink socket fd: 0, or
 * -1.  The link group hears the change: an RTM_NEWLINK of the link.
 */
int	 nl_link_inet_conf(int fd, int index, int conf, uint32_t value);

/*
 * An IPv4 neighbour as rtnetlink says it (RTM_NEWNEIGH): its link, its
 * address, its MAC -- an entry with none (incomplete, failed) is no
 * neighbour -- and the clock ticks since the kernel last updated it,
 * UINT32_MAX when not said.
 */
#define NL_NEIGH_MAX	1024		/* gc_thresh3's default */
struct nl_neigh {
	int		index;
	uint32_t	addr;			/* network order */
	uint8_t		mac[NL_LINK_MAC];
	uint32_t	age;
};

/* One message h into n: 0, or -1 when h is no IPv4 neighbour with a MAC. */
int	 nl_neigh_parse(const struct nlmsghdr *h, struct nl_neigh *n);
/*
 * Link index's IPv4 neighbours, a dump, into v, max at most; none sent,
 * the kernel's table read.  Bounded: a poll of 1 s a read and
 * NL_DUMP_READS (net_nl.c) reads.  Their count, or -1.
 */
int	 nl_neigh_dump(int index, struct nl_neigh *v, int max);
/* The newest of v's n neighbours with MAC mac: its index in v, or -1. */
int	 nl_neigh_by_mac(const struct nl_neigh *v, int n, const uint8_t *mac);

#endif
