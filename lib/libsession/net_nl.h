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
 * no library: nftables' batches (net_nat.c), the uplink's move to a
 * netns of its own (net_uplink.c), and the route to the host's resolver
 * (privsep.c, byol).
 */

#include <net/if.h>			/* IFNAMSIZ */

#include <stddef.h>
#include <stdint.h>

#define NLBUF_MAX	16384		/* above ensure's batch, the largest */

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
 * A link as rtnetlink says it (RTM_GETLINK): the net VM has no sysfs,
 * and one message gives one link's name, index and MACs at once.
 * A MAC is 0 unless the kernel gave exactly NL_LINK_MAC bytes; the
 * permanent one is 0 when the link has none.
 */
#define NL_LINK_MAC	6
struct nl_link {
	int		index;
	char		name[IFNAMSIZ];
	unsigned int	type;			/* ARPHRD_* */
	unsigned int	flags;			/* IFF_* */
	int		master;			/* IFLA_MASTER; 0: none */
	int		carrier;		/* -1: absent */
	long		ups;			/* carrier_up_count; -1 */
	uint8_t		own[NL_LINK_MAC];
	uint8_t		perm[NL_LINK_MAC];
};

/* One link, by index, or by name when index is 0: 0, or -1 (none). */
int	 nl_link_get(const char *name, int index, struct nl_link *l);

/*
 * The links in the caller's netns that keep (NULL: every one) takes,
 * into l[0..max): their count; -1 on a failure, or when more are kept
 * than fit -- none is ever dropped unsaid.
 */
int	 nl_link_all(struct nl_link *l, int max,
	    int (*keep)(const struct nl_link *, void *), void *arg);

/*
 * A route as rtnetlink says it (RTM_GETROUTE): its type (RTN_UNICAST out
 * a device, RTN_LOCAL to this host's own address, ...) and its device's
 * index (0: none given).
 */
struct nlmsghdr;
struct nl_route {
	unsigned int	type;
	int		oif;
};

/* The route of h, an RTM_NEWROUTE for IPv4: 0, or -1 when h is none. */
int	 nl_route_parse(const struct nlmsghdr *h, struct nl_route *r);

/*
 * The route this host takes to dst (host order), the main lookup by
 * destination alone: 0, or -1 with errno -- the kernel's refusal
 * (ENETUNREACH: no route), or EPROTO for an answer not a route.
 */
int	 nl_route_get(uint32_t dst, struct nl_route *r);

#endif
