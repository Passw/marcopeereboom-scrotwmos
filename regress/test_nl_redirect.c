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

/*
 * test_nl_redirect -- dev.vm's redirect (net_nl.c nl_redirect) with real
 * frames, in a netns of its own: three veth pairs, p0-p1 the switch port's
 * stand-in, a0-a1 and b0-b1 two adapters'.  p1 and a1 redirected to each
 * other: a frame sent on a0 comes out on p0 whole, and one sent on p0 on
 * a0; none on b0.  Then p1 and b1, as a second adapter after the first is
 * gone: p0's frames reach b0 and no longer a0.  Frames go in and come out
 * on AF_PACKET sockets, of a protocol no stack here has.
 *
 * Needs root.  FAIL_ON_SKIP=1 makes a skip the failure.
 */

#define _GNU_SOURCE	/* unshare(2), CLONE_NEWNET */

#include "lib/libsession/net_nl.h"
#include "regress/tally.h"

#include <sys/socket.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/netlink.h>

#include <errno.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define PROTO		0x88b5	/* IEEE 802 local experimental */
#define FRAME_LEN	60
#define WAIT_MS		500

/* A packet socket on link name, PROTO alone: its fd, or -1. */
static int
tap(const char *name)
{
	struct sockaddr_ll	sll;
	int			fd;

	if ((fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC,
	    htons(PROTO))) < 0)
		return (-1);
	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(PROTO);
	sll.sll_ifindex = (int)if_nametoindex(name);
	if (sll.sll_ifindex == 0 ||
	    bind(fd, (struct sockaddr *)&sll, sizeof(sll)) != 0) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/* Frame mark sent on fd: a stranger's MAC to a stranger's, mark its body. */
static int
send_frame(int fd, unsigned char mark)
{
	unsigned char	f[FRAME_LEN];

	memset(f, mark, sizeof(f));
	memcpy(f, "\x02\x00\x00\x00\x00\x99", ETH_ALEN);
	memcpy(f + ETH_ALEN, "\x02\x00\x00\x00\x00\x98", ETH_ALEN);
	f[12] = PROTO >> 8;
	f[13] = PROTO & 0xff;
	return (send(fd, f, sizeof(f), 0) == (ssize_t)sizeof(f) ? 0 : -1);
}

/* 1 when a frame came on fd within WAIT_MS, whole and of mark; else 0. */
static int
got_frame(int fd, unsigned char mark)
{
	struct pollfd	p = { fd, POLLIN, 0 };
	unsigned char	f[FRAME_LEN + 64];
	ssize_t		n;
	size_t		i;

	while (poll(&p, 1, WAIT_MS) == 1) {
		if ((n = recv(fd, f, sizeof(f), 0)) != FRAME_LEN)
			continue;
		for (i = 14; i < FRAME_LEN && f[i] == mark; i++)
			;
		if (i == FRAME_LEN && memcmp(f,
		    "\x02\x00\x00\x00\x00\x99", ETH_ALEN) == 0)
			return (1);
	}
	return (0);
}

/* Pair name0-name1 made and both up over rt: 0, or -1. */
static int
pair(int rt, const char *name0, const char *name1)
{
	return (nl_veth_add(rt, name0, name1, NULL) == 0 &&
	    nl_link_up(rt, (int)if_nametoindex(name0), 1) == 0 &&
	    nl_link_up(rt, (int)if_nametoindex(name1), 1) == 0 ? 0 : -1);
}

/* p1 and adapter's end n1 redirected each to the other over rt. */
static int
join(int rt, const char *n1)
{
	int	p = (int)if_nametoindex("p1"), a = (int)if_nametoindex(n1);
	const unsigned int	on = IFF_UP | IFF_PROMISC;

	return (nl_redirect(rt, a, p) == 0 && nl_redirect(rt, p, a) == 0 &&
	    nl_link_flags(rt, p, on, on) == 0 &&
	    nl_link_flags(rt, a, on, on) == 0 ? 0 : -1);
}

int
main(void)
{
	int	rt, p0, a0, b0, ok;

	tally_plan(3);
	if (geteuid() != 0)
		tally_skip("needs root");
	if (unshare(CLONE_NEWNET) != 0)
		tally_skip("no netns of its own: %s", strerror(errno));
	if ((rt = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
	    NETLINK_ROUTE)) < 0 || pair(rt, "p0", "p1") != 0 ||
	    pair(rt, "a0", "a1") != 0 || pair(rt, "b0", "b1") != 0)
		tally_skip("no veth: %s", strerror(errno));
	if ((p0 = tap("p0")) < 0 || (a0 = tap("a0")) < 0 ||
	    (b0 = tap("b0")) < 0)
		tally_skip("no packet socket: %s", strerror(errno));

	ok = join(rt, "a1") == 0;
	if (!ok)
		tally_detail("redirect: %s", strerror(errno));
	ok = ok && send_frame(a0, 0xa1) == 0 && got_frame(p0, 0xa1) &&
	    send_frame(p0, 0xb2) == 0 && got_frame(a0, 0xb2) &&
	    !got_frame(b0, 0xb2);
	tally_check(ok, "an adapter's frames out of the port whole, the "
	    "port's out of the adapter, none out of another");

	/* The first adapter gone, a second one's: the port's made again. */
	ok = nl_link_del(rt, "a0") == 0 && join(rt, "b1") == 0;
	if (!ok)
		tally_detail("again: %s", strerror(errno));
	ok = ok && send_frame(p0, 0xc3) == 0 && got_frame(b0, 0xc3) &&
	    send_frame(b0, 0xd4) == 0 && got_frame(p0, 0xd4);
	tally_check(ok, "a second adapter's, the port's redirect made again "
	    "to it");

	/* The same pair twice: its qdisc made again, not refused. */
	ok = join(rt, "b1") == 0 && send_frame(b0, 0xe5) == 0 &&
	    got_frame(p0, 0xe5);
	tally_check(ok, "the same adapter twice: its redirect made again");
	return (tally_done());
}
