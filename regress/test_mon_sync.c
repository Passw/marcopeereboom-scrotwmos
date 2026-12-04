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
 * test_mon_sync -- the monitor's sync channel (lib/libsession/mon_sync.c)
 * and the compositor's rules for the net VM's bus (net_relay.c), with no
 * VM and no compositor: the channel's pair as the monitor makes it, its
 * records as each end checks them, the transport's refusals, and the
 * relay's table -- what goes to the trunk, what comes back, what closes
 * it.  And the bus pair as the launcher makes it (session_bus_pair):
 * the trunk's takes no descriptor either way, a client's only at the
 * compositor's end.
 */

#include "lib/libbus/bus_conn.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/mon_async.h"
#include "lib/libsession/mon_sync.h"
#include "lib/libsession/net_relay.h"
#include "lib/libsession/net_switch.h"
#include "lib/libsession/net_tap.h"
#include "lib/libsession/net_time.h"
#include "lib/libsession/session.h"
#include "regress/fail_on.h"
#include "tally.h"
#include "net_tags.h"

#include <sys/socket.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


/* A pipe's read end reads EOF: no copy of its write end is open. */
static int
eof(int rd)
{
	char	c;

	return (read(rd, &c, 1) == 0);
}

/* A pipe, its read end non-blocking, so a leaked write end reads EAGAIN. */
static void
nb_pipe(int pv[2])
{
	if (pipe(pv) != 0 || fcntl(pv[0], F_SETFL, O_NONBLOCK) != 0) {
		perror("pipe");
		exit(1);
	}
}

/* sendmsg on s with fds[0..n) in one SCM_RIGHTS; its return, errno. */
static int
send_fds(int s, const void *buf, size_t len, const int *fds, int n)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(3 * sizeof(int))];
	} cm;
	struct msghdr	 msg;
	struct iovec	 iov;
	struct cmsghdr	*c;

	iov.iov_base = (void *)(uintptr_t)buf;
	iov.iov_len = len;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	if (n > 0) {
		memset(&cm, 0, sizeof(cm));
		msg.msg_control = cm.b;
		msg.msg_controllen = CMSG_SPACE((size_t)n * sizeof(int));
		c = CMSG_FIRSTHDR(&msg);
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		c->cmsg_len = CMSG_LEN((size_t)n * sizeof(int));
		memcpy(CMSG_DATA(c), fds, (size_t)n * sizeof(int));
	}
	return (sendmsg(s, &msg, MSG_DONTWAIT | MSG_NOSIGNAL) == -1 ? -1 : 0);
}

static struct mon_sync_rec
rec(uint64_t op, uint64_t gen, uint64_t tag, uint64_t addr)
{
	struct mon_sync_rec	r;

	r.op = op;
	r.gen = gen;
	r.tag = tag;
	r.addr = addr;
	r.reach = op == MON_SYNC_ADD ? SESSION_REACH_GUEST : 0;
	return (r);
}

static uint64_t
plan(uint32_t tag)
{
	struct net_tap	nt;

	(void)net_tap_plan(tag, &nt);
	return (nt.guest_addr);
}

/*
 * The pair: the monitor's end takes no descriptor (EPERM at the sender),
 * the compositor's does; both SEQPACKET and close-on-exec.
 */
static void
test_pair(void)
{
	struct mon_sync_rec	r = rec(MON_SYNC_READY, 1, 0, 0), in;
	int			sv[2], pv[2], fd, type = 0;
	socklen_t		len = sizeof(type);

	/* The floor is 6.16: a pair it cannot make is a failure. */
	if (mon_sync_pair(sv) != 0) {
		tally_check(0, "pair: made (SO_PASSRIGHTS, Linux 6.16)");
		return;
	}
	nb_pipe(pv);
	tally_check(getsockopt(sv[0], SOL_SOCKET, SO_TYPE, &type, &len) == 0 &&
	    type == SOCK_SEQPACKET && (fcntl(sv[0], F_GETFD) & FD_CLOEXEC) &&
	    (fcntl(sv[1], F_GETFD) & FD_CLOEXEC),
	    "pair: SEQPACKET, close-on-exec both ends");
	errno = 0;
	tally_check(send_fds(sv[1], &r, sizeof(r), &pv[1], 1) == -1 &&
	    errno == EPERM, "pair: a descriptor to the monitor's end: EPERM");
	tally_check(net_rec_send(sv[0], &r, sizeof(r), pv[1]) == 0 &&
	    net_rec_recv(sv[1], &in, sizeof(in), &fd) == 0 && fd >= 0,
	    "pair: the compositor's end takes one (the trunk's bus)");
	if (fd >= 0)
		(void)close(fd);
	(void)close(pv[1]);
	tally_check(eof(pv[0]), "pair: and nothing of it left open");
	(void)close(pv[0]);
	(void)close(sv[0]);
	(void)close(sv[1]);
}

/*
 * The transport's refusals (net_rec_recv): a record short or long, two
 * descriptors, all EPROTO with every descriptor closed; an empty record
 * told from EOF; EAGAIN with none waiting.
 */
static void
test_transport(void)
{
	struct mon_sync_rec	r = rec(MON_SYNC_ADD, 1, 3, plan(3)), in;
	char			big[48];
	int			sv[2], pv[2], qv[2], two[2], fd;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
		perror("socketpair");
		exit(1);
	}
	errno = 0;
	tally_check(net_rec_recv(sv[1], &in, sizeof(in), &fd) == -1 &&
	    errno == EAGAIN && fd == -1, "transport: none waiting: EAGAIN");
	tally_check(net_rec_send(sv[0], &r, 24, -1) == 0 &&
	    net_rec_recv(sv[1], &in, sizeof(in), &fd) == -1 &&
	    errno == EPROTO && in.op == MON_SYNC_ADD,
	    "transport: a short record: EPROTO, what came kept");
	memset(big, 0, sizeof(big));
	tally_check(net_rec_send(sv[0], big, sizeof(big), -1) == 0 &&
	    net_rec_recv(sv[1], &in, sizeof(in), &fd) == -1 &&
	    errno == EPROTO, "transport: a long record: EPROTO");
	nb_pipe(pv);
	nb_pipe(qv);
	two[0] = pv[1];
	two[1] = qv[1];
	tally_check(send_fds(sv[0], &r, sizeof(r), two, 2) == 0 &&
	    net_rec_recv(sv[1], &in, sizeof(in), &fd) == -1 &&
	    errno == EPROTO && fd == -1,
	    "transport: two descriptors: EPROTO");
	(void)close(pv[1]);
	(void)close(qv[1]);
	tally_check(eof(pv[0]) && eof(qv[0]), "transport: and both closed");
	tally_check(net_rec_send(sv[0], "", 0, -1) == 0 &&
	    net_rec_recv(sv[1], &in, sizeof(in), &fd) == -1 &&
	    errno == EPROTO, "transport: an empty record, not EOF: EPROTO");
	(void)close(sv[0]);
	tally_check(net_rec_recv(sv[1], &in, sizeof(in), &fd) == -1 &&
	    errno == ENOTCONN, "transport: the peer gone: ENOTCONN");
	(void)close(sv[1]);
	(void)close(pv[0]);
	(void)close(qv[0]);
}

/* Each end's check: the ops each takes, and nothing stray. */
static void
test_checks(void)
{
	struct mon_sync_rec	r;

	r = rec(MON_SYNC_TRUNK, 1, 0, 0);
	tally_check(mon_sync_comp_valid(&r, 5) && !mon_sync_comp_valid(&r, -1),
	    "comp: TRUNK with a descriptor, not without");
	r = rec(MON_SYNC_ADD, 1, 3, plan(3));
	tally_check(mon_sync_comp_valid(&r, -1) && !mon_sync_comp_valid(&r, 5),
	    "comp: ADD at the tag's plan, never with a descriptor");
	r = rec(MON_SYNC_ADD, 1, 3, plan(4));
	tally_check(!mon_sync_comp_valid(&r, -1),
	    "comp: ADD at another's plan");
	r = rec(MON_SYNC_ADD, 1, NET_SWITCH_PORTS + 1, plan(NET_SWITCH_PORTS +
	    1));
	tally_check(!mon_sync_comp_valid(&r, -1),
	    "comp: ADD a tag past the ports");
	r = rec(MON_SYNC_ADD, 1, NET_TAG_BACKUP, plan(NET_TAG_BACKUP));
	tally_check(mon_sync_comp_valid(&r, -1),
	    "comp: ADD ttvm's tag, "
	    "past the sessions'");
	r = rec(MON_SYNC_ADD, 1, 3, plan(3));
	r.reach = SESSION_REACH_LAN;
	tally_check(mon_sync_comp_valid(&r, -1), "comp: ADD of reach lan");
	r.reach = SESSION_REACH_FULL;
	tally_check(mon_sync_comp_valid(&r, -1), "comp: ADD of reach full");
	r.reach = 0;
	tally_check(!mon_sync_comp_valid(&r, -1), "comp: ADD of reach 0");
	r.reach = SESSION_REACH_NONE;
	tally_check(!mon_sync_comp_valid(&r, -1),
	    "comp: ADD of reach none: a port reaches something");
	r.reach = SESSION_REACH_FULL + 1;
	tally_check(!mon_sync_comp_valid(&r, -1),
	    "comp: ADD of a reach past full");
	r = rec(MON_SYNC_DEL, 1, 3, 0);
	r.reach = SESSION_REACH_GUEST;
	tally_check(!mon_sync_comp_valid(&r, -1),
	    "comp: DEL with a stray reach");
	r = rec(MON_SYNC_TRUNK, 1, 0, 0);
	r.reach = SESSION_REACH_GUEST;
	tally_check(!mon_sync_comp_valid(&r, 5),
	    "comp: TRUNK with a stray reach");
	r = rec(MON_SYNC_DROPPED, 1, 3, 0);
	r.reach = SESSION_REACH_GUEST;
	tally_check(!mon_sync_mon_valid(&r, -1),
	    "mon: DROPPED with a stray reach");
	r = rec(MON_SYNC_DEL, 1, 32, 0);
	tally_check(mon_sync_comp_valid(&r, -1), "comp: DEL tag 32");
	r = rec(MON_SYNC_DEL, 1, 0, 0);
	tally_check(!mon_sync_comp_valid(&r, -1), "comp: DEL tag 0");
	r = rec(MON_SYNC_DEL, 1, 3, 7);
	tally_check(!mon_sync_comp_valid(&r, -1),
	    "comp: DEL with a stray addr");
	r = rec(MON_SYNC_TRUNK, 1, 3, 0);
	tally_check(!mon_sync_comp_valid(&r, 5),
	    "comp: TRUNK with a stray tag");
	r = rec(MON_SYNC_TRUNK, 1, 0, 9);
	tally_check(!mon_sync_comp_valid(&r, 5),
	    "comp: TRUNK with a stray addr");
	r = rec(MON_SYNC_DEL, 1, 3, 0);
	tally_check(!mon_sync_comp_valid(&r, 5), "comp: DEL with a descriptor");
	r = rec(MON_SYNC_TRUNK, 0, 0, 0);
	tally_check(!mon_sync_comp_valid(&r, 5), "comp: generation 0");
	/* The screen's three ends. */
	r = rec(MON_SYNC_SCREEN, 1, MON_SYNC_SCREEN_BUS, 0);
	tally_check(mon_sync_comp_valid(&r, 5) && !mon_sync_comp_valid(&r,
	    -1) &&
	    !mon_sync_mon_valid(&r, 5),
	    "comp: SCREEN with a descriptor, not without; never the monitor's");
	r = rec(MON_SYNC_SCREEN, 1, MON_SYNC_SCREEN_IMPORT, 0);
	tally_check(mon_sync_comp_valid(&r, 5), "comp: SCREEN, its import end");
	r = rec(MON_SYNC_SCREEN, 1, 0, 0);
	tally_check(!mon_sync_comp_valid(&r, 5), "comp: SCREEN of no end");
	r = rec(MON_SYNC_SCREEN, 1, MON_SYNC_SCREEN_IMPORT + 1, 0);
	tally_check(!mon_sync_comp_valid(&r, 5),
	    "comp: SCREEN past its three ends");
	r = rec(MON_SYNC_SCREEN, 1, MON_SYNC_SCREEN_FRAME, 9);
	tally_check(!mon_sync_comp_valid(&r, 5),
	    "comp: SCREEN with a stray addr");
	r = rec(MON_SYNC_SCREEN, 1, MON_SYNC_SCREEN_FRAME, 0);
	r.reach = SESSION_REACH_GUEST;
	tally_check(!mon_sync_comp_valid(&r, 5),
	    "comp: SCREEN with a stray reach");
	r = rec(MON_SYNC_SCREEN, 0, MON_SYNC_SCREEN_BUS, 0);
	tally_check(!mon_sync_comp_valid(&r, 5),
	    "comp: SCREEN of generation 0");
	r = rec(MON_SYNC_SCREEN, MON_SYNC_GEN_NONE, MON_SYNC_SCREEN_BUS, 0);
	tally_check(!mon_sync_comp_valid(&r, 5),
	    "comp: SCREEN at MON_SYNC_GEN_NONE");
	r = rec(0, 1, 0, 0);
	tally_check(!mon_sync_comp_valid(&r, -1) && !mon_sync_mon_valid(&r, -1),
	    "both: op 0");
	r = rec(MON_SYNC_READY, 1, 0, 0);
	tally_check(!mon_sync_comp_valid(&r, -1) && mon_sync_mon_valid(&r, -1),
	    "READY: the monitor's, not the compositor's");
	tally_check(!mon_sync_mon_valid(&r, 5), "mon: never a descriptor");
	r = rec(MON_SYNC_READY, 1, 2, 0);
	tally_check(!mon_sync_mon_valid(&r, -1), "mon: READY with a stray tag");
	r = rec(MON_SYNC_LOST, 1, 0, 0);
	tally_check(mon_sync_mon_valid(&r, -1), "mon: LOST");
	r = rec(MON_SYNC_DROPPED, 1, 32, 0);
	tally_check(mon_sync_mon_valid(&r, -1), "mon: DROPPED tag 32");
	r = rec(MON_SYNC_DROPPED, 1, NET_SWITCH_PORTS + 1, 0);
	tally_check(!mon_sync_mon_valid(&r, -1),
	    "mon: DROPPED a tag past the ports");
	r = rec(MON_SYNC_DROPPED, 1, 3, 1);
	tally_check(!mon_sync_mon_valid(&r, -1),
	    "mon: DROPPED with a stray addr");
	r = rec(MON_SYNC_DROPPED, 0, 3, 0);
	tally_check(!mon_sync_mon_valid(&r, -1), "mon: generation 0");
	r = rec(MON_SYNC_ADD, 1, 3, plan(3));
	tally_check(!mon_sync_mon_valid(&r, -1), "mon: an ADD is not its");

	/* TIME: either op, any d; the monitor judges d. */
	r = rec(MON_SYNC_TIME, 1, NET_TIME_OFFSET, (uint64_t)-5000000LL);
	tally_check(mon_sync_mon_valid(&r, -1) && !mon_sync_comp_valid(&r, -1),
	    "TIME: the monitor's, not the compositor's, d negative");
	r = rec(MON_SYNC_TIME, 1, NET_TIME_STEP, (uint64_t)INT64_MIN);
	tally_check(mon_sync_mon_valid(&r, -1), "mon: TIME, a STEP, INT64_MIN");
	r = rec(MON_SYNC_TIME, 1, 0, 0);
	tally_check(!mon_sync_mon_valid(&r, -1), "mon: TIME op 0");
	r = rec(MON_SYNC_TIME, 1, 3, 0);
	tally_check(!mon_sync_mon_valid(&r, -1), "mon: TIME op 3");
	r = rec(MON_SYNC_TIME, 1, NET_TIME_OFFSET, 0);
	tally_check(!mon_sync_mon_valid(&r, 5), "mon: TIME with a descriptor");
	r = rec(MON_SYNC_TIME, 0, NET_TIME_OFFSET, 0);
	tally_check(!mon_sync_mon_valid(&r, -1), "mon: TIME of generation 0");

	/* UPLINK: the lease, none or held; nothing else. */
	r = rec(MON_SYNC_UPLINK, 1, MON_SYNC_UPLINK_LEASE, 0);
	tally_check(mon_sync_mon_valid(&r, -1) && !mon_sync_comp_valid(&r, -1),
	    "UPLINK: the monitor's, not the compositor's");
	r = rec(MON_SYNC_UPLINK, 1, MON_SYNC_UPLINK_NONE, 0);
	tally_check(mon_sync_mon_valid(&r, -1), "mon: UPLINK, no lease");
	r = rec(MON_SYNC_UPLINK, 1, MON_SYNC_UPLINK_LEASE + 1, 0);
	tally_check(!mon_sync_mon_valid(&r, -1), "mon: UPLINK, a state past");
	r = rec(MON_SYNC_UPLINK, 1, MON_SYNC_UPLINK_LEASE, 1);
	tally_check(!mon_sync_mon_valid(&r, -1), "mon: UPLINK, a stray addr");
}

/*
 * The dead end: the compositor takes it with gen MON_SYNC_GEN_NONE, a
 * dead end's code the table has, nothing else set; the monitor never.
 * And MON_SYNC_GEN_NONE is no trunk's: every net op refuses it.
 */
static void
test_deadend(void)
{
	static const struct {
		struct mon_sync_rec	 r;
		int			 fd, ok;
		const char		*what;
	} t[] = {
		{ { MON_SYNC_DEADEND, MON_SYNC_GEN_NONE, ALERT_SWMDATA_TWO, 0,
		    0 },
		    -1, 1, "deadend: swmdata twice" },
		{ { MON_SYNC_DEADEND, MON_SYNC_GEN_NONE,
		    ALERT_SWMDATA_OPEN, 0, 0 },
		    -1, 1, "deadend: swmdata not opened" },
		{ { MON_SYNC_DEADEND, 0, ALERT_SWMDATA_TWO, 0, 0 },
		    -1, 0, "deadend: gen 0" },
		{ { MON_SYNC_DEADEND, 1, ALERT_SWMDATA_TWO, 0, 0 },
		    -1, 0, "deadend: gen 1, the first trunk's" },
		{ { MON_SYNC_DEADEND, 7, ALERT_SWMDATA_TWO, 0, 0 },
		    -1, 0, "deadend: a later trunk's gen" },
		{ { 0, 0, 0, 0, 0 },
		    -1, 0, "a zeroed record" },
		{ { MON_SYNC_DEADEND, MON_SYNC_GEN_NONE, 0, 0, 0 },
		    -1, 0, "deadend: code 0" },
		{ { MON_SYNC_DEADEND, MON_SYNC_GEN_NONE, ALERT_DISK_LINE, 0,
		    0 },
		    -1, 0, "deadend: a recoverable code" },
		{ { MON_SYNC_DEADEND, MON_SYNC_GEN_NONE,
		    ALERT_CODE(1, ALERT_S_DISK, 1, 0x99), 0, 0 },
		    -1, 0, "deadend: a dead end the table does not have" },
		{ { MON_SYNC_DEADEND, MON_SYNC_GEN_NONE,
		    (1ULL << 32) | ALERT_SWMDATA_TWO, 0, 0 },
		    -1, 0, "deadend: a code above 32 bits" },
		{ { MON_SYNC_DEADEND, MON_SYNC_GEN_NONE, ALERT_SWMDATA_TWO, 1,
		    0 },
		    -1, 0, "deadend: a stray addr" },
		{ { MON_SYNC_DEADEND, MON_SYNC_GEN_NONE, ALERT_SWMDATA_TWO, 0,
		    SESSION_REACH_GUEST },
		    -1, 0, "deadend: a stray reach" },
		{ { MON_SYNC_DEADEND, MON_SYNC_GEN_NONE, ALERT_SWMDATA_TWO, 0,
		    0 },
		    5, 0, "deadend: a descriptor" },
		{ { MON_SYNC_TRUNK, MON_SYNC_GEN_NONE, 0, 0, 0 },
		    5, 0, "TRUNK at MON_SYNC_GEN_NONE" },
		{ { MON_SYNC_DEL, MON_SYNC_GEN_NONE, 3, 0, 0 },
		    -1, 0, "DEL at MON_SYNC_GEN_NONE" },
		/* The world's mark (world_mark.h), about no trunk too. */
		{ { MON_SYNC_MARK, MON_SYNC_GEN_NONE, 0x0701ff, 0, 0 },
		    -1, 1, "mark: the last color, two words" },
		{ { MON_SYNC_MARK, MON_SYNC_GEN_NONE, 0, 0, 0 },
		    -1, 1, "mark: the first words, the first color" },
		{ { MON_SYNC_MARK, MON_SYNC_GEN_NONE, 0x080000, 0, 0 },
		    -1, 0, "mark: a color past the eight" },
		{ { MON_SYNC_MARK, MON_SYNC_GEN_NONE, 1ULL << 40, 0, 0 },
		    -1, 0, "mark: a tag above 24 bits" },
		{ { MON_SYNC_MARK, 1, 0x0102, 0, 0 },
		    -1, 0, "mark: a trunk's gen" },
		{ { MON_SYNC_MARK, MON_SYNC_GEN_NONE, 0x0102, 0, 0 },
		    5, 0, "mark: a descriptor" },
		{ { MON_SYNC_MARK, MON_SYNC_GEN_NONE, 0x0102, 1, 0 },
		    -1, 0, "mark: a stray addr" },
		{ { MON_SYNC_MARK, MON_SYNC_GEN_NONE, 0x0102, 0,
		    SESSION_REACH_GUEST },
		    -1, 0, "mark: a stray reach" },
		/* dev.vm's bus, once a boot. */
		{ { MON_SYNC_DEVVM, MON_SYNC_GEN_NONE, 0, 0, 0 },
		    5, 1, "devvm: its bus" },
		{ { MON_SYNC_DEVVM, MON_SYNC_GEN_NONE, 0, 0, 0 },
		    -1, 0, "devvm: no descriptor" },
		{ { MON_SYNC_DEVVM, 1, 0, 0, 0 },
		    5, 0, "devvm: a trunk's gen" },
		{ { MON_SYNC_DEVVM, MON_SYNC_GEN_NONE, 1, 0, 0 },
		    5, 0, "devvm: a stray tag" },
		{ { MON_SYNC_DEVVM, MON_SYNC_GEN_NONE, 0, 1, 0 },
		    5, 0, "devvm: a stray addr" },
		{ { MON_SYNC_DEVVM, MON_SYNC_GEN_NONE, 0, 0,
		    SESSION_REACH_GUEST },
		    5, 0, "devvm: a stray reach" },
	};
	static const struct {
		struct mon_sync_rec	 r;
		const char		*what;
	} m[] = {
		{ { MON_SYNC_READY, MON_SYNC_GEN_NONE, 0, 0, 0 },
		    "mon: READY at MON_SYNC_GEN_NONE" },
		{ { MON_SYNC_DROPPED, MON_SYNC_GEN_NONE, 3, 0, 0 },
		    "mon: DROPPED at MON_SYNC_GEN_NONE" },
		{ { MON_SYNC_LOST, MON_SYNC_GEN_NONE, 0, 0, 0 },
		    "mon: LOST at MON_SYNC_GEN_NONE" },
		{ { MON_SYNC_TIME, MON_SYNC_GEN_NONE, NET_TIME_OFFSET, 0, 0 },
		    "mon: TIME at MON_SYNC_GEN_NONE" },
		{ { MON_SYNC_DEADEND, MON_SYNC_GEN_NONE, ALERT_SWMDATA_TWO, 0,
		    0 },
		    "mon: a dead end, as sent" },
		{ { MON_SYNC_DEADEND, 1, ALERT_SWMDATA_TWO, 0, 0 },
		    "mon: a dead end with a trunk's gen" },
		{ { MON_SYNC_DEADEND, 1, 0, 0, 0 },
		    "mon: a dead end with a trunk's gen and no code" },
		{ { MON_SYNC_MARK, MON_SYNC_GEN_NONE, 0x0102, 0, 0 },
		    "mon: a mark, as sent" },
		{ { MON_SYNC_DEVVM, MON_SYNC_GEN_NONE, 0, 0, 0 },
		    "mon: dev.vm's bus, as sent" },
	};
	struct mon_sync_rec	r;
	size_t			i;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++)
		tally_check(mon_sync_comp_valid(&t[i].r, t[i].fd) == t[i].ok,
		    "%s", t[i].what);
	r = rec(MON_SYNC_ADD, 1, 3, plan(3));
	r.gen = MON_SYNC_GEN_NONE - 1;
	tally_check(mon_sync_comp_valid(&r, -1),
	    "comp: a trunk's gen one below MON_SYNC_GEN_NONE");
	/* ADD at its plan: refused by the gen alone. */
	r = rec(MON_SYNC_ADD, MON_SYNC_GEN_NONE, 3, plan(3));
	tally_check(!mon_sync_comp_valid(&r, -1),
	    "comp: ADD at MON_SYNC_GEN_NONE");
	for (i = 0; i < sizeof(m) / sizeof(m[0]); i++)
		tally_check(!mon_sync_mon_valid(&m[i].r, -1), "%s", m[i].what);
}

/*
 * The two channels are apart: the async pair full to EAGAIN, a dead end
 * on the sync pair still goes, whole, and is read as sent.
 */
static void
test_deadend_apart(void)
{
	struct mon_async_rec	 a;
	struct mon_sync_rec	 r, in;
	char			 why[MON_ASYNC_WHY];
	int			 av[2], sv[2], fd, n;

	if (mon_async_pair(av) != 0 || mon_sync_pair(sv) != 0) {
		perror("pair");
		exit(1);
	}
	if (mon_async_pack(&a, ALERT_END_FAILED, 1, 1, "full", why,
	    sizeof(why)) != 0) {
		fprintf(stderr, "pack: %s\n", why);
		exit(1);
	}
	for (n = 0; net_rec_send(av[0], &a, sizeof(a), -1) == 0; n++)
		;
	tally_check(n > 0 && errno == EAGAIN,
	    "apart: the async pair fills to EAGAIN");
	r = rec(MON_SYNC_DEADEND, MON_SYNC_GEN_NONE, ALERT_SWMDATA_NONE, 0);
	tally_check(net_rec_send(sv[0], &r, sizeof(r), -1) == 0,
	    "apart: a dead end goes on the sync pair");
	tally_check(net_rec_recv(sv[1], &in, sizeof(in), &fd) == 0 &&
	    fd == -1 &&
	    memcmp(&in, &r, sizeof(r)) == 0 && mon_sync_comp_valid(&in, fd),
	    "apart: and is read whole, and taken");
	(void)close(av[0]);
	(void)close(av[1]);
	(void)close(sv[0]);
	(void)close(sv[1]);
}

/* An ACK of the minor, as bus_conn_hello_take reads one. */
static struct bus_msg
ack(uint64_t minor)
{
	struct bus_msg	m;

	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_HELLO_ACK;
	m.hdr.len = sizeof(m.u.hello_ack);
	m.u.hello_ack.endian = BUS_ENDIAN_MAGIC;
	m.u.hello_ack.version_major = BUS_VERSION_MAJOR;
	m.u.hello_ack.version_minor = minor;
	return (m);
}

static struct bus_msg
dropped(uint64_t tag)
{
	struct bus_msg	m;

	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_NET_PORT_DROPPED;
	m.hdr.len = sizeof(m.u.net_port_dropped);
	m.u.net_port_dropped.tag = tag;
	return (m);
}

/* A relay of generation 3, its handshake taken from a minor 13 peer. */
static void
ready(struct net_relay *r, struct bus_conn *c)
{
	struct mon_sync_rec	out;
	struct bus_msg		a = ack(BUS_MINOR_NET_MODE);

	bus_conn_init(c, -1, BUS_ROLE_COMPOSITOR);
	net_relay_trunk(r, 3);
	(void)net_relay_from_trunk(r, c, &a, 0, &out);
}

/*
 * The net VM's Wi-Fi on the relay: a SCAN and a LINK the bus takes,
 * kept, nothing for the monitor; one it refuses closes the trunk's bus; a
 * new trunk holds none of the last's.
 */
static void
test_relay_wifi(void)
{
	static struct bus_msg	m;
	struct net_relay	r;
	struct bus_conn		c;
	struct mon_sync_rec	out;

	ready(&r, &c);
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_NET_WIFI_LINK;
	m.hdr.len = sizeof(m.u.net_wifi_link);
	m.u.net_wifi_link.state = BUS_WIFI_LINK_UP;
	memcpy(m.u.net_wifi_link.net.ssid, "home", 4);
	m.u.net_wifi_link.net.ssid_len = 4;
	m.u.net_wifi_link.net.sec = BUS_WIFI_SEC_SAE;
	m.u.net_wifi_link.net.signal = -50;
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == 0 &&
	    r.wifi_link.state == BUS_WIFI_LINK_UP &&
	    r.wifi_link.net.ssid_len == 4, "relay: a LINK kept, nothing on");
	m.u.net_wifi_link.state = 9;
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == -1,
	    "relay: a LINK the bus refuses: close");
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_NET_WIFI_SCAN;
	m.hdr.len = sizeof(m.u.net_wifi_scan);
	m.u.net_wifi_scan.n = 1;
	m.u.net_wifi_scan.net[0].sec = BUS_WIFI_SEC_OPEN;
	m.u.net_wifi_scan.net[0].signal = -70;
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == 0 &&
	    r.wifi_scan.n == 1, "relay: a SCAN kept, nothing on");
	m.u.net_wifi_scan.n = 2;
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == -1,
	    "relay: a SCAN the bus refuses: close");
	m.u.net_wifi_scan.n = 1;
	(void)net_relay_from_trunk(&r, &c, &m, 0, &out);
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_NET_WIFI_LINK;
	m.hdr.len = sizeof(m.u.net_wifi_link);
	m.u.net_wifi_link.state = BUS_WIFI_LINK_DOWN;
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == 0 &&
	    r.wifi_link.state == BUS_WIFI_LINK_DOWN && r.wifi_scan.n == 0,
	    "relay: the radio off: its last scan gone too");
	net_relay_trunk(&r, 4);
	tally_check(r.wifi_scan.n == 0 && r.wifi_link.state == 0,
	    "relay: a new trunk holds no Wi-Fi of the last");
}

/*
 * The relay's table: before READY only the ACK of a minor-7 peer, which
 * gives READY; records of the monitor only after READY and only of its
 * generation; a DEL remembered, and one DROPPED for it relayed, once;
 * everything else from the trunk closes its bus, and LOST names the
 * generation.
 */
static void
test_relay(void)
{
	struct net_relay	r;
	struct bus_conn		c;
	struct mon_sync_rec	in, out;
	struct bus_msg		m, b;

	bus_conn_init(&c, -1, BUS_ROLE_COMPOSITOR);
	net_relay_trunk(&r, 3);
	in = rec(MON_SYNC_ADD, 3, 2, plan(2));
	tally_check(net_relay_from_mon(&r, &in, &b) == 0 && b.hdr.type == 0,
	    "relay: an ADD before READY is not sent");
	m = ack(1);
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == -1 && !r.ready,
	    "relay: a minor 1 peer: close, no READY");
	bus_conn_init(&c, -1, BUS_ROLE_COMPOSITOR);
	net_relay_trunk(&r, 3);
	m = ack(BUS_MINOR_NET_REACH - 1);
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == -1 && !r.ready,
	    "relay: a minor 7 peer, whose ADD has no reach: close, no READY");
	bus_conn_init(&c, -1, BUS_ROLE_COMPOSITOR);
	net_relay_trunk(&r, 3);
	m = ack(10);
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == -1 && !r.ready,
	    "relay: a minor 10 peer, whose NET_UPLINK is shorter: close, no "
	    "READY");
	bus_conn_init(&c, -1, BUS_ROLE_COMPOSITOR);
	net_relay_trunk(&r, 3);
	m = ack(BUS_MINOR_NET_STATS - 1);
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == -1 && !r.ready,
	    "relay: a minor 16 peer, whose NET_STATS has no dev.vm port: "
	    "close, no READY");
	bus_conn_init(&c, -1, BUS_ROLE_COMPOSITOR);
	net_relay_trunk(&r, 3);
	m = ack(BUS_MINOR_NET_MODE - 1);
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == -1 && !r.ready,
	    "relay: a minor 18 peer, whose uplink mode has no dev.vm place: "
	    "close, no READY");
	bus_conn_init(&c, -1, BUS_ROLE_COMPOSITOR);
	net_relay_trunk(&r, 3);
	m = dropped(2);
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == -1,
	    "relay: a DROPPED before the ACK: close");
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_SURFACE_CREATE;
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == -1,
	    "relay: a surface before the ACK: close");

	ready(&r, &c);
	tally_check(r.ready && c.handshake_done &&
	    c.peer_minor == BUS_MINOR_NET_MODE,
	    "relay: the ACK of a minor 19 peer: ready");
	m = ack(BUS_MINOR_NET_MODE);
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == -1,
	    "relay: a second ACK: close");
	in = rec(MON_SYNC_ADD, 3, 2, plan(2));
	tally_check(net_relay_from_mon(&r, &in, &b) == 1 &&
	    b.hdr.type == BUS_MSG_NET_PORT_ADD &&
	    b.hdr.len == sizeof(b.u.net_port_add) &&
	    b.u.net_port_add.tag == 2 && b.u.net_port_add.addr == plan(2) &&
	    b.u.net_port_add.reach == BUS_NET_REACH_GUEST,
	    "relay: an ADD after READY: NET_PORT_ADD, as it is");
	in.reach = SESSION_REACH_LAN;
	tally_check(net_relay_from_mon(&r, &in, &b) == 1 &&
	    b.u.net_port_add.reach == BUS_NET_REACH_LAN &&
	    bus_msg_validate_net_port_add(&b.u.net_port_add,
	    NET_SWITCH_PORTS) == 0,
	    "relay: an ADD of reach lan: its reach as it is, valid");
	in = rec(MON_SYNC_ADD, 2, 2, plan(2));
	tally_check(net_relay_from_mon(&r, &in, &b) == 0,
	    "relay: a record of another generation is dropped");
	in = rec(MON_SYNC_TRUNK, 3, 0, 0);
	tally_check(net_relay_from_mon(&r, &in, &b) == 0,
	    "relay: TRUNK is not relayed");
	m = dropped(2);
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == -1,
	    "relay: a DROPPED with no DEL relayed: close");

	ready(&r, &c);
	in = rec(MON_SYNC_DEL, 3, 2, 0);
	tally_check(net_relay_from_mon(&r, &in, &b) == 1 &&
	    b.hdr.type == BUS_MSG_NET_PORT_DEL && b.u.net_port_del.tag == 2 &&
	    net_tags_are(r.dels, NET_TAG_BIT(2)),
	    "relay: a DEL: NET_PORT_DEL, remembered");
	m = dropped(3);
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == -1,
	    "relay: a DROPPED of another tag: close");
	ready(&r, &c);
	in = rec(MON_SYNC_DEL, 3, 2, 0);
	(void)net_relay_from_mon(&r, &in, &b);
	m = dropped(2);
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == 1 &&
	    out.op == MON_SYNC_DROPPED && out.gen == 3 && out.tag == 2 &&
	    net_tags_are(r.dels, 0),
	    "relay: the DROPPED of the DEL: relayed, once");
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == -1,
	    "relay: a second DROPPED of it: close");
	/*
	 * With a DEL of tag 1 waiting, so only the relay's own rules can
	 * refuse: a DROPPED past the ports, and a PONG or a frame whose
	 * first field reads 1.
	 */
	ready(&r, &c);
	in = rec(MON_SYNC_DEL, 3, 1, 0);
	(void)net_relay_from_mon(&r, &in, &b);
	m = dropped(NET_SWITCH_PORTS + 1);
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == -1 &&
	    net_tags_are(r.dels, NET_TAG_BIT(1)),
	    "relay: a DROPPED past the ports, a DEL waiting: close");
	m = dropped(1);
	m.hdr.type = BUS_MSG_FRAME_DAMAGE;
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == -1 &&
	    net_tags_are(r.dels, NET_TAG_BIT(1)),
	    "relay: a frame after READY, its first field a waiting tag: "
	    "close");
	m.hdr.type = BUS_MSG_PONG;
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == -1 &&
	    net_tags_are(r.dels, NET_TAG_BIT(1)),
	    "relay: a PONG, none asked, its first field a waiting tag: "
	    "close");
	net_relay_lost(&r, &out);
	tally_check(out.op == MON_SYNC_LOST && out.gen == 3 && out.tag == 0 &&
	    out.addr == 0 && mon_sync_mon_valid(&out, -1),
	    "relay: LOST names its generation, and the monitor takes it");
}

static struct bus_msg
ntime(uint64_t op, int64_t d)
{
	struct bus_msg	m;

	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_NET_TIME;
	m.hdr.len = sizeof(m.u.net_time);
	m.u.net_time.op = op;
	m.u.net_time.ns = (uint64_t)d;
	return (m);
}

/*
 * NET_UPLINK through the relay: each relayed as UPLINK of the generation,
 * its state the tag, the monitor's; a state the bus refuses closes it.
 */
static void
test_relay_uplink(void)
{
	struct net_relay	r;
	struct bus_conn		c;
	struct mon_sync_rec	out;
	struct bus_msg		m;

	bus_conn_init(&c, -1, BUS_ROLE_COMPOSITOR);
	net_relay_trunk(&r, 3);
	m = ack(BUS_MINOR_NET_MODE);
	(void)net_relay_from_trunk(&r, &c, &m, 0, &out);
	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_NET_UPLINK;
	m.hdr.len = sizeof(m.u.net_uplink);
	m.u.net_uplink.state = BUS_NET_UPLINK_LEASE;
	m.u.net_uplink.addr = 1;
	m.u.net_uplink.kind = BUS_NET_UPLINK_WIRED;
	tally_check(net_relay_from_trunk(&r, &c, &m, 1000, &out) == 1 &&
	    out.op == MON_SYNC_UPLINK && out.gen == 3 &&
	    out.tag == MON_SYNC_UPLINK_LEASE && mon_sync_mon_valid(&out, -1) &&
	    r.uplink.addr == 1,
	    "relay uplink: a lease: UPLINK of its generation, the monitor's; "
	    "kept for F5");
	m.u.net_uplink.state = 0;
	tally_check(net_relay_from_trunk(&r, &c, &m, 1000, &out) == -1,
	    "relay uplink: state 0: close");
}

/* A NET_STATS at ms: the uplink and port 3 with these counts. */
static struct bus_msg
nstats(uint64_t ms, uint64_t rx, uint64_t tx, uint64_t ifindex)
{
	struct bus_msg	m;

	memset(&m, 0, sizeof(m));
	m.hdr.type = BUS_MSG_NET_STATS;
	m.hdr.len = sizeof(m.u.net_stats);
	m.u.net_stats.ms = ms;
	m.u.net_stats.uplink = 1;
	m.u.net_stats.up.ifindex = 2;
	m.u.net_stats.up.rx_bytes = rx * 2;
	m.u.net_stats.up.tx_bytes = tx * 2;
	m.u.net_stats.up.drops = 7;
	setbit(m.u.net_stats.held, 2);
	m.u.net_stats.port[2].ifindex = ifindex;
	m.u.net_stats.port[2].rx_bytes = rx;
	m.u.net_stats.port[2].tx_bytes = tx;
	m.u.net_stats.port[2].rx_pkts = rx / 1000;
	m.u.net_stats.port[2].tx_pkts = tx / 1000;
	return (m);
}

/*
 * Each NIC's counters through the relay, F5's network top, by its
 * function in the net VM: three, each its own rates, found by function
 * whatever the list's order; one not read, "-"; a function the net VM
 * has no device of, none; NET_STATUS of another trunk, none.
 */
static void
test_relay_nics(void)
{
	struct net_relay	r;
	struct bus_conn		c;
	struct mon_sync_rec	out;
	struct net_rate		rt;
	struct bus_msg		m;
	int			i;

	ready(&r, &c);
	for (i = 0; i < 2; i++) {
		m = nstats(1000 + 1000 * (uint64_t)i, 0, 0, 5);
		m.u.net_stats.nnic = 3;
		m.u.net_stats.nic[0].at = 2 << 3;
		m.u.net_stats.nic[0].c.ifindex = 3;
		m.u.net_stats.nic[0].c.rx_bytes = 1024 * 10 * (uint64_t)i;
		m.u.net_stats.nic[1].at = 2 << 3 | 1;
		m.u.net_stats.nic[1].c.ifindex = 4;
		m.u.net_stats.nic[1].c.tx_bytes = 1024 * 20 * (uint64_t)i;
		m.u.net_stats.nic[1].c.drops = 2;
		m.u.net_stats.nic[2].at = 4 << 3;
		m.u.net_stats.nic[2].c.ifindex = 7;
		m.u.net_stats.nic[2].c.rx_pkts = 30 * (uint64_t)i;
		tally_check(net_relay_from_trunk(&r, &c, &m, 1000, &out) == 0,
		    "nics: a NET_STATS with three NICs kept");
	}
	tally_check(net_relay_nic(&r, 3, 2 << 3) == 0 &&
	    net_relay_nic(&r, 3, 2 << 3 | 1) == 1 &&
	    net_relay_nic(&r, 3, 4 << 3) == 2 &&
	    net_relay_nic(&r, 3, 3 << 3) == -1,
	    "nics: each by its function; one with no device, none");
	tally_check(net_relay_nic(&r, 2, 2 << 3) == -1 &&
	    net_relay_nic(&r, 4, 2 << 3) == -1,
	    "nics: NET_STATUS of another trunk: none");
	tally_check(net_relay_rate(&r, NET_RELAY_NIC(0), &rt) == 0 &&
	    rt.rx_kib == 10 && rt.tx_kib == 0 && rt.ifindex == 3,
	    "nics: the first port's rates");
	tally_check(net_relay_rate(&r, NET_RELAY_NIC(1), &rt) == 0 &&
	    rt.tx_kib == 20 && rt.rx_kib == 0 && rt.drops == 2,
	    "nics: the second port's, its own, its drops");
	tally_check(net_relay_rate(&r, NET_RELAY_NIC(2), &rt) == 0 &&
	    rt.rx_pps == 30 && rt.ifindex == 7,
	    "nics: another card's, its own");
	tally_check(net_relay_rate(&r, NET_RELAY_NIC(3), &rt) == -1 &&
	    rt.rx_kib == NET_RATE_NONE, "nics: past nnic: not known");
	m = nstats(3000, 0, 0, 5);
	m.u.net_stats.nnic = 1;
	m.u.net_stats.nic[0].at = 2 << 3;
	(void)net_relay_from_trunk(&r, &c, &m, 3000, &out);
	tally_check(net_relay_rate(&r, NET_RELAY_NIC(0), &rt) == -1 &&
	    rt.rx_kib == NET_RATE_NONE && rt.drops == NET_RATE_NONE &&
	    net_relay_nic(&r, 3, 2 << 3) == 0,
	    "nics: one not read: listed, its counts not known");
}

/*
 * NET_STATS through the relay, F5's network top: kept, never the
 * monitor's; the rates from the last two samples, the net VM's ms
 * apart: KiB and packets a second; a wrap of a counter a small delta;
 * one gone back a reset, "-"; a port not in a sample, a new device, the
 * time not forward, a first sample, "-" each.
 */
static void
test_relay_stats(void)
{
	struct net_relay	r;
	struct bus_conn		c;
	struct mon_sync_rec	out;
	struct net_rate		rt;
	struct bus_msg		m;

	bus_conn_init(&c, -1, BUS_ROLE_COMPOSITOR);
	net_relay_trunk(&r, 3);
	m = ack(BUS_MINOR_NET_MODE);
	(void)net_relay_from_trunk(&r, &c, &m, 0, &out);
	tally_check(net_relay_rate(&r, 0, &rt) == -1 &&
	    rt.rx_kib == NET_RATE_NONE && rt.drops == NET_RATE_NONE &&
	    rt.ifindex == 0, "stats: none yet: the uplink not known");
	m = nstats(1000, 1024 * 1024, 2048, 5);
	tally_check(net_relay_from_trunk(&r, &c, &m, 1000, &out) == 0 &&
	    out.op == 0 && r.nstats == 1, "stats: kept, nothing to the "
	    "monitor");
	tally_check(net_relay_rate(&r, 3, &rt) == 0 &&
	    rt.rx_kib == NET_RATE_NONE && rt.tx_pps == NET_RATE_NONE &&
	    rt.drops == 0 && rt.ifindex == 5,
	    "stats: one sample: held, its rates not known");
	m = nstats(3000, 3 * 1024 * 1024, 4096, 5);
	(void)net_relay_from_trunk(&r, &c, &m, 3000, &out);
	tally_check(net_relay_rate(&r, 3, &rt) == 0 && rt.rx_kib == 1024 &&
	    rt.tx_kib == 1 && rt.rx_pps == 1048 && rt.tx_pps == 1 &&
	    rt.drops == 0, "stats: two samples 2 s apart: KiB and packets a "
	    "second");
	tally_check(net_relay_rate(&r, 0, &rt) == 0 && rt.rx_kib == 2048 &&
	    rt.tx_kib == 2 && rt.drops == 7,
	    "stats: the uplink's own, its drops as counted");
	r.stats.up.drops = UINT64_MAX;
	tally_check(net_relay_rate(&r, 0, &rt) == 0 && rt.drops == LLONG_MAX,
	    "stats: drops past a long long: capped");
	r.stats.up.drops = 7;
	tally_check(net_relay_rate(&r, 4, &rt) == -1 &&
	    rt.rx_kib == NET_RATE_NONE && rt.drops == NET_RATE_NONE,
	    "stats: a port with no device: not known");
	tally_check(net_relay_rate(&r, NET_RELAY_NIC(0), &rt) == -1 &&
	    net_relay_nic(&r, 3, 2 << 3) == -1,
	    "stats: no NIC: none known");
	tally_check(net_relay_rate(&r, NET_RELAY_KEYS, &rt) == -1,
	    "stats: a tag past the NICs: not known");

	/* A counter wraps: modulo 2^64, a small delta. */
	m = nstats(4000, UINT64_MAX - 1023, 4096, 5);
	(void)net_relay_from_trunk(&r, &c, &m, 4000, &out);
	m = nstats(5000, 1024 * 1024 - 1024, 4096, 5);
	(void)net_relay_from_trunk(&r, &c, &m, 5000, &out);
	tally_check(net_relay_rate(&r, 3, &rt) == 0 && rt.rx_kib == 1024 &&
	    rt.tx_kib == 0, "stats: a counter that wrapped: its delta");
	/* One gone back: the device's counters started again. */
	m = nstats(6000, 1000, 4096, 5);
	(void)net_relay_from_trunk(&r, &c, &m, 6000, &out);
	tally_check(net_relay_rate(&r, 3, &rt) == 0 &&
	    rt.rx_kib == NET_RATE_NONE && rt.tx_kib == 0,
	    "stats: a counter gone back: a reset, not known");
	/* A new device on the tag: not compared with the old. */
	m = nstats(7000, 5000000, 9000, 6);
	(void)net_relay_from_trunk(&r, &c, &m, 7000, &out);
	tally_check(net_relay_rate(&r, 3, &rt) == 0 &&
	    rt.rx_kib == NET_RATE_NONE && rt.tx_kib == NET_RATE_NONE &&
	    rt.ifindex == 6, "stats: a new ifindex: not known");
	/* The time not forward. */
	m = nstats(7000, 6000000, 9000, 6);
	(void)net_relay_from_trunk(&r, &c, &m, 7000, &out);
	tally_check(net_relay_rate(&r, 3, &rt) == 0 &&
	    rt.rx_kib == NET_RATE_NONE, "stats: the same ms: not known");
	/* The port gone from the newer; then back, not in the older. */
	m = nstats(8000, 6000000, 9000, 6);
	memset(m.u.net_stats.held, 0, sizeof(m.u.net_stats.held));
	memset(&m.u.net_stats.port[2], 0, sizeof(m.u.net_stats.port[2]));
	m.u.net_stats.uplink = 0;
	memset(&m.u.net_stats.up, 0, sizeof(m.u.net_stats.up));
	(void)net_relay_from_trunk(&r, &c, &m, 8000, &out);
	tally_check(net_relay_rate(&r, 3, &rt) == -1 &&
	    net_relay_rate(&r, 0, &rt) == -1,
	    "stats: the port and the uplink gone: not known");
	m = nstats(9000, 7000000, 9000, 6);
	(void)net_relay_from_trunk(&r, &c, &m, 9000, &out);
	tally_check(net_relay_rate(&r, 3, &rt) == 0 &&
	    rt.rx_kib == NET_RATE_NONE, "stats: back, not in the older: "
	    "not known");
	setbit(m.u.net_stats.held, NET_SWITCH_PORTS);
	tally_check(net_relay_from_trunk(&r, &c, &m, 9000, &out) == -1,
	    "stats: one the bus refuses: close");
	net_relay_trunk(&r, 4);
	tally_check(r.nstats == 0 && net_relay_rate(&r, 3, &rt) == -1 &&
	    net_relay_nic(&r, 4, 2 << 3) == -1,
	    "stats: a new trunk: none kept, no NIC");

	test_relay_nics();

	tally_check(net_rate_of(0, 1000, 0, 1) == NET_RATE_NONE &&
	    net_rate_of(10, 5, 1000, 1) == NET_RATE_NONE &&
	    net_rate_of(UINT64_MAX, 9, 1000, 1) == 10 &&
	    net_rate_of(0, 1500, 1000, 1) == 1500 &&
	    net_rate_of(0, 3, 2000, 1) == 1 &&
	    net_rate_of(0, (uint64_t)INT_MAX * 2, 1000, 1) == INT_MAX &&
	    net_rate_of(0, 2147483999, 1000, 1) == INT_MAX &&
	    net_rate_of(0, 4096, 1000, 1024) == 4,
	    "rate: ms 0, gone back, a wrap, the second's share, a cap at "
	    "INT_MAX, by unit");
	tally_check(net_rate_of(0, 3600, NET_RATE_MS_MAX, 1) == 1 &&
	    net_rate_of(0, UINT64_MAX / 2, NET_RATE_MS_MAX + 1, 1) ==
	    NET_RATE_NONE && net_rate_of(0, UINT64_MAX / 2,
	    UINT64_MAX / 1000 + 1, 1) == NET_RATE_NONE &&
	    net_rate_of(0, 5, UINT64_MAX, 1) == NET_RATE_NONE,
	    "rate: an hour apart taken; past it, and ms whose * 1000 would "
	    "overflow, not known");
}

/*
 * NET_TIME through the relay: only after READY, only from a peer
 * at minor 3; one per NET_RELAY_TIME_MS, the rest dropped (0), never
 * closing the bus and never queued, so a flood leaves the channel to
 * READY and DROPPED; each relayed as TIME of the generation, d as it
 * came.
 */
static void
test_relay_time(void)
{
	struct net_relay	r;
	struct bus_conn		c;
	struct mon_sync_rec	in, out;
	struct bus_msg		m, b;
	int			i, n;

	bus_conn_init(&c, -1, BUS_ROLE_COMPOSITOR);
	net_relay_trunk(&r, 3);
	m = ntime(NET_TIME_OFFSET, 1);
	tally_check(net_relay_from_trunk(&r, &c, &m, 1000, &out) == -1,
	    "relay time: before READY: close");

	bus_conn_init(&c, -1, BUS_ROLE_COMPOSITOR);
	net_relay_trunk(&r, 3);
	m = ack(BUS_MINOR_NET_MODE);
	tally_check(net_relay_from_trunk(&r, &c, &m, 0, &out) == 1 && r.ready &&
	    !r.timed, "relay time: a minor 13 peer is ready, nothing timed");
	m = ntime(0, 1);
	tally_check(net_relay_from_trunk(&r, &c, &m, 1000, &out) == -1,
	    "relay time: op 0: close");
	m = ntime(NET_TIME_OFFSET, -5000000);
	tally_check(net_relay_from_trunk(&r, &c, &m, 1000, &out) == 1 &&
	    out.op == MON_SYNC_TIME && out.gen == 3 &&
	    out.tag == NET_TIME_OFFSET && (int64_t)out.addr == -5000000 &&
	    mon_sync_mon_valid(&out, -1),
	    "relay time: the first: TIME, d as it came, the monitor's");
	m = ntime(NET_TIME_STEP, 200LL * 1000000000);
	tally_check(net_relay_from_trunk(&r, &c, &m,
	    1000 + NET_RELAY_TIME_MS - 1,
	    &out) == 0 && out.op == 0 && r.drops == 1,
	    "relay time: 1 ms short of 32 s: dropped, counted, the bus kept");
	tally_check(net_relay_from_trunk(&r, &c, &m, 1000 + NET_RELAY_TIME_MS,
	    &out) == 1 && out.tag == NET_TIME_STEP &&
	    (int64_t)out.addr == 200LL * 1000000000,
	    "relay time: at 32 s: relayed");
	for (i = n = 0; i < 10000; i++)
		if (net_relay_from_trunk(&r, &c, &m, 1000 +
		    NET_RELAY_TIME_MS, &out) != 0)
			n++;
	tally_check(n == 0 && r.drops == 1 + 10000,
	    "relay time: a flood of 10000 at once: none relayed, none "
	    "closing, each counted");
	in = rec(MON_SYNC_DEL, 3, 2, 0);
	(void)net_relay_from_mon(&r, &in, &b);
	m = dropped(2);
	tally_check(net_relay_from_trunk(&r, &c, &m, 1000 + NET_RELAY_TIME_MS,
	    &out) == 1 && out.op == MON_SYNC_DROPPED && out.tag == 2,
	    "relay time: after the flood, a DROPPED still relayed");
	net_relay_trunk(&r, 4);
	tally_check(!r.timed && r.time_ms == 0 && r.drops == 0,
	    "relay time: a new trunk has timed and dropped nothing");
}

/*
 * The trunk's bus pair, as the launcher makes it: no descriptor either
 * way; a client's takes one at the compositor's end, as its framebuffer
 * comes on it, and none at its own.
 */
static void
test_bus_pair(void)
{
	struct session_config	cfg;
	int			sv[2], pv[2];
	char			c = 'x';

	memset(&cfg, 0, sizeof(cfg));
	cfg.net = SESSION_NET_TRUNK;
	if (session_bus_pair(&cfg, sv) != 0) {
		tally_check(0, "bus pair: made (SO_PASSRIGHTS, Linux 6.16)");
		return;
	}
	nb_pipe(pv);
	errno = 0;
	tally_check(send_fds(sv[0], &c, 1, &pv[1], 1) == -1 && errno == EPERM,
	    "bus pair: trunk: the compositor to the VMM, no descriptor");
	errno = 0;
	tally_check(send_fds(sv[1], &c, 1, &pv[1], 1) == -1 && errno == EPERM,
	    "bus pair: trunk: the VMM to the compositor, no descriptor");
	tally_check((fcntl(sv[0], F_GETFD) & FD_CLOEXEC) &&
	    (fcntl(sv[1], F_GETFD) & FD_CLOEXEC), "bus pair: close-on-exec");
	(void)close(sv[0]);
	(void)close(sv[1]);
	cfg.net = SESSION_NET_SWITCH;
	cfg.kind = SESSION_KIND_VM;
	tally_check(session_bus_pair(&cfg, sv) == 0 &&
	    send_fds(sv[1], &c, 1, &pv[1], 1) == 0,
	    "bus pair: a VM's: the compositor's end takes a descriptor");
	errno = 0;
	tally_check(send_fds(sv[0], &c, 1, &pv[1], 1) == -1 && errno == EPERM,
	    "bus pair: a VM's: the VMM's end takes none");
	(void)close(sv[0]);
	(void)close(sv[1]);
	cfg.kind = SESSION_KIND_CONTAINER;
	tally_check(session_bus_pair(&cfg, sv) == 0 &&
	    send_fds(sv[0], &c, 1, &pv[1], 1) == 0 &&
	    send_fds(sv[1], &c, 1, &pv[1], 1) == 0,
	    "bus pair: a container's: both ends take a descriptor (dom0 "
	    "gives its buffers)");
	(void)close(sv[0]);
	(void)close(sv[1]);
	(void)close(pv[1]);
	tally_check(eof(pv[0]), "bus pair: nothing left open");
	(void)close(pv[0]);
}

/*
 * The compositor's check of the trunk's bus (net_relay_bus_valid): a
 * stream socket whose end takes no descriptor, and nothing else.
 */
static void
test_bus_valid(void)
{
	int	sv[2], pv[2];

	if (net_rights_pair(SOCK_STREAM, NET_RIGHTS_OFF_0, sv) != 0) {
		tally_check(0,
		    "bus valid: a pair made (SO_PASSRIGHTS, Linux 6.16)");
		return;
	}
	tally_check(net_relay_bus_valid(sv[0]) && !net_relay_bus_valid(sv[1]),
	    "bus valid: a stream end that refuses rights; not one that takes");
	(void)close(sv[0]);
	(void)close(sv[1]);
	if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_BOTH, sv) != 0)
		exit(1);
	tally_check(!net_relay_bus_valid(sv[0]), "bus valid: not a SEQPACKET");
	(void)close(sv[0]);
	(void)close(sv[1]);
	if (pipe(pv) != 0)
		exit(1);
	tally_check(!net_relay_bus_valid(pv[0]) && !net_relay_bus_valid(-1),
	    "bus valid: not a pipe, not -1");
	(void)close(pv[0]);
	(void)close(pv[1]);
	if ((pv[0] = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) == -1)
		exit(1);
	tally_check(!net_relay_bus_valid(pv[0]),
	    "bus valid: not a stream socket that cannot say (TCP)");
	(void)close(pv[0]);
}

/*
 * The pair maker on a kernel that refuses the option (fail_on, in a
 * child): -1 with ENOPROTOOPT, and nothing left open.
 */
static void
test_pair_refused(void)
{
	pid_t	pid;
	int	st, sv[2], low;

	if ((pid = fork()) == -1)
		exit(1);
	if (pid == 0) {
		if ((low = open("/dev/null", O_RDONLY)) == -1)
			_exit(2);
		(void)close(low);	/* the pair's first end lands here */
		if (fail_on(low, -1) != 0)
			_exit(3);
		errno = 0;
		if (mon_sync_pair(sv) != -1 || errno != ENOPROTOOPT ||
		    sv[0] != -1 || sv[1] != -1 || fcntl(low, F_GETFD) != -1)
			_exit(1);
		_exit(0);
	}
	tally_check(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0,
	    "pair: the option refused: -1, ENOPROTOOPT, nothing open");
}

int
main(void)
{
	tally_plan(182);
	fprintf(stderr, "=== mon_sync ===\n");
	test_pair();
	test_transport();
	test_checks();
	test_deadend();
	test_deadend_apart();
	test_relay();
	test_relay_wifi();
	test_relay_time();
	test_relay_uplink();
	test_relay_stats();
	test_bus_pair();
	test_bus_valid();
	test_pair_refused();
	return (tally_done());
}
