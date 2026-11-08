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
 * test_mon_async -- the monitor's async channel (lib/libsession/mon_async.c)
 * with no monitor and no compositor: the pair as the monitor makes it,
 * one way and taking no descriptor; the record, packed and checked field
 * by field; the monitor's send, which drops and counts on a full socket,
 * says so at most once a second, and tells the count as one ALERT_LOST
 * when there is room; and the compositor's read of a burst.  Time is
 * passed in, never slept.
 */

#include "lib/libsession/alert.h"
#include "lib/libsession/mon_async.h"
#include "tally.h"
#include "lib/libsession/net_trunk.h"	/* NET_TRUNK_NAME */
#include "lib/libsession/net_switch.h"
#include "lib/libsession/privsep.h"	/* MONITOR_MAX_SESSIONS */
#include "regress/fail_on.h"

#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


/* A time well past the monitor's start, in milliseconds. */
#define T0	100000

/* The last reason a pack or a read gave. */
static char	said[MON_ASYNC_WHY];

/* mon_async_pack, its reason kept in said. */
static int
pack(struct mon_async_rec *r, uint32_t code, uint32_t object,
    uint32_t count, const char *name)
{
	return (mon_async_pack(r, code, object, count, name, said,
	    sizeof(said)));
}

/*
 * mon_async_read on fd, as the compositor's end, at T0, a line said then:
 * a refusal is held, not said, and counted into *refused.  A read that
 * ends closes fd.
 */
static size_t
take(int fd, struct mon_async_rec *out, size_t max, size_t *refused,
    int *ended)
{
	struct mon_async	c;
	size_t			n;

	mon_async_init(&c, fd);
	c.said_ms = T0;
	n = mon_async_read(&c, out, max, T0, ended);
	*refused += c.unsaid;
	return (n);
}

static void
pair(int sv[2])
{
	if (mon_async_pair(sv) != 0)
		err(1, "mon_async_pair");
}

/* Read every record waiting on the compositor's end; how many. */
static size_t
drain(int fd)
{
	struct mon_async_rec	out[MON_ASYNC_BURST];
	size_t			n, all = 0, refused = 0;
	int			ended = 0;

	do {
		n = take(fd, out, MON_ASYNC_BURST, &refused, &ended);
		all += n;
	} while (n == MON_ASYNC_BURST);
	return (all);
}

static void
test_pair(void)
{
	struct mon_async_rec	r;
	struct pollfd		pfd;
	int			sv[2], pv[2], type = 0;
	socklen_t		len = sizeof(type);
	char			c;

	pair(sv);
	if (pipe(pv) != 0)
		err(1, "pipe");
	(void)pack(&r, ALERT_END_CRASH, 2, 1, "work");
	tally_check(getsockopt(sv[0], SOL_SOCKET, SO_TYPE, &type, &len) == 0 &&
	    type == SOCK_SEQPACKET && (fcntl(sv[0], F_GETFD) & FD_CLOEXEC) &&
	    (fcntl(sv[1], F_GETFD) & FD_CLOEXEC),
	    "pair: SEQPACKET, close-on-exec both ends");
	errno = 0;
	tally_check(net_rec_send(sv[1], &r, sizeof(r), -1) == -1 &&
	    errno == EPIPE,
	    "pair: the compositor's end cannot send: EPIPE");
	errno = 0;
	tally_check(net_rec_send(sv[1], &r, sizeof(r), pv[1]) == -1 &&
	    errno == EPIPE,
	    "pair: nor a descriptor: EPIPE");
	errno = 0;
	tally_check(net_rec_send(sv[0], &r, sizeof(r), pv[1]) == -1 &&
	    errno == EPERM,
	    "pair: the monitor's end sends no descriptor: EPERM");
	tally_check(net_rec_send(sv[0], &r, sizeof(r), -1) == 0 &&
	    read(sv[1], &r, sizeof(r)) == (ssize_t)sizeof(r),
	    "pair: the monitor's end sends a record, the compositor's "
	    "reads it");
	pfd.fd = sv[0];
	pfd.events = POLLIN;
	pfd.revents = 0;
	tally_check(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN) &&
	    recv(sv[0], &c, 1, MSG_DONTWAIT) == 0,
	    "pair: the monitor's end, shut, polls readable and reads EOF");
	(void)close(sv[0]);
	(void)close(sv[1]);
	(void)close(pv[0]);
	(void)close(pv[1]);
}

/*
 * The pair on a kernel that refuses a call it makes (fail_on, fail_call,
 * in a child): -1 with the call's errno, and nothing left open.
 */
static int
pair_refused(int how)
{
	pid_t	pid;
	int	st, sv[2] = { 7, 7 }, low, next;

	(void)fflush(stderr);
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		/* The two lowest free numbers, where the pair's ends land. */
		if ((low = open("/dev/null", O_RDONLY)) == -1 ||
		    (next = open("/dev/null", O_RDONLY)) == -1)
			_exit(2);
		(void)close(low);
		(void)close(next);
		if ((how == 0 ? fail_on(low, -1) :
		    fail_call(SYS_shutdown, EINVAL)) != 0)
			_exit(3);
		errno = 0;
		if (mon_async_pair(sv) != -1 ||
		    errno != (how == 0 ? ENOPROTOOPT : EINVAL) ||
		    sv[0] != -1 || sv[1] != -1 ||
		    fcntl(low, F_GETFD) != -1 || fcntl(next, F_GETFD) != -1)
			exit(1);
		exit(0);
	}
	return (waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0);
}

/* check r and say whether it failed on the check named what. */
static int
fails_check(const struct mon_async_rec *r, const char *what)
{
	char	why[MON_ASYNC_WHY];

	why[0] = '\0';
	return (mon_async_check(r, why, sizeof(why)) == -1 &&
	    strncmp(why, what, strlen(what)) == 0 &&
	    why[strlen(what)] == ' ');
}

static void
test_record(void)
{
	struct mon_async_rec	r, g;
	char			why[MON_ASYNC_WHY];
	char			longname[SESSION_NAME_MAX + 1];

	tally_check(pack(&g, ALERT_END_CRASH, 2, 1, "work") == 0 &&
	    g.code == ALERT_END_CRASH && g.object == 2 && g.count == 1 &&
	    strcmp(g.name, "work") == 0 &&
	    mon_async_check(&g, why, sizeof(why)) == 0,
	    "record: a session's alert packs and checks");
	tally_check(pack(&r, ALERT_DISK_LINE, ALERT_OBJ_NONE, 1,
	    NULL) == 0 && strcmp(r.name, MON_ASYNC_NAME_NONE) == 0 &&
	    r.object == ALERT_OBJ_NONE,
	    "record: no session, no object: the named none, never 0");
	tally_check(pack(&r, ALERT_LOST, ALERT_END_HOSTILE, 7, NULL) == 0,
	    "record: ALERT_LOST carries a count above 1");
	tally_check(pack(&r, ALERT_NET_KILL, ALERT_OBJ_NONE, 1,
	    MON_ASYNC_NAME_NONE) == 0 &&
	    mon_async_check(&r, why, sizeof(why)) == 0 &&
	    pack(&r, ALERT_NET_BACKOFF, ALERT_OBJ_NONE, 1,
	    MON_ASYNC_NAME_NONE) == 0 &&
	    mon_async_check(&r, why, sizeof(why)) == 0 &&
	    pack(&r, ALERT_NET_CRASH, ALERT_OBJ_NONE, 1, NET_TRUNK_NAME) ==
	    -1 && strncmp(said, "name ", 5) == 0,
	    "record: the net VM's alerts pack and check, named \".\" -- its "
	    "trunk's own name, with a dot, never");
	memset(longname, 'a', SESSION_NAME_MAX);
	longname[SESSION_NAME_MAX] = '\0';
	tally_check(pack(&r, ALERT_END_CRASH, 2, 1, longname) == -1 &&
	    strncmp(said, "name too long", strlen("name too long")) == 0,
	    "record: a long name refused, and said");
	tally_check(pack(&r, ALERT_END_CRASH, 2, 1, "a/b") == -1 &&
	    pack(&r, ALERT_SWMDATA_TWO, 2, 1, "work") == -1,
	    "record: the packer refuses a bad name, a dead end");

	r = g; r.code = 0;
	tally_check(fails_check(&r, "code"), "refused: code 0");
	r = g; r.code = 0x05010001;
	tally_check(fails_check(&r, "code"),
	    "refused: a code the table does not have");
	r = g; r.code = ALERT_SWMDATA_NONE;
	tally_check(fails_check(&r, "code a dead end"),
	    "refused: a dead end: it goes on the sync channel");
	r = g; r.object = 0;
	tally_check(fails_check(&r, "object"), "refused: object 0");
	r = g; r.object = MONITOR_MAX_SESSIONS + 1;
	tally_check(fails_check(&r, "object"), "refused: a slot past the last");
	r = g; r.object = MONITOR_MAX_SESSIONS;
	tally_check(mon_async_check(&r, why, sizeof(why)) == 0,
	    "record: the last slot taken");
	r = g; r.code = ALERT_LOST; r.object = ALERT_OBJ_NONE;
	tally_check(fails_check(&r, "object"),
	    "refused: ALERT_LOST about none");
	r = g; r.code = ALERT_LOST; r.object = 3;
	tally_check(fails_check(&r, "object"),
	    "refused: ALERT_LOST whose object is a slot, not a code");
	r = g; r.code = ALERT_LOST; r.object = ALERT_SWMDATA_KEY;
	tally_check(fails_check(&r, "object"),
	    "refused: ALERT_LOST whose worst is a dead end");
	r = g; r.code = ALERT_GPU_RESET; r.object = 0;
	tally_check(fails_check(&r, "object"),
	    "refused: a GPU alert about object 0");
	r = g; r.code = ALERT_GPU_RESET; r.object = ALERT_OBJ_NONE;
	tally_check(fails_check(&r, "object"),
	    "refused: a GPU alert about none");
	r = g; r.code = ALERT_GPU_RESET;
	r.object = alert_gpu_obj("0000:01:00.0", 1);
	tally_check(mon_async_check(&r, why, sizeof(why)) == 0 &&
	    r.object == 0x00000100U, "record: a GPU alert about an address");
	r.object = alert_gpu_obj("10000:e1:00.0", 2);
	tally_check(mon_async_check(&r, why, sizeof(why)) == 0 &&
	    r.object == (ALERT_GPU_OBJ_INDEX | 3),
	    "record: a GPU in a VMD domain, by its index");
	r.count = 0;
	tally_check(fails_check(&r, "count"), "refused: a GPU alert counted 0");
	r.count = 1; memset(r.name, 'a', sizeof(r.name));
	tally_check(fails_check(&r, "name unterminated"),
	    "refused: a GPU alert whose name has no NUL");
	r = g; r.code = ALERT_GPU_LEFT;
	r.object = alert_gpu_obj("0000:01:00.0", 1);
	tally_check(mon_async_check(&r, why, sizeof(why)) == 0,
	    "record: a hand-off alert about its GPU");
	r.object = ALERT_OBJ_NONE;
	tally_check(fails_check(&r, "object"),
	    "refused: a hand-off alert about no GPU");
	r = g; r.code = ALERT_GPU_ROM_NEW;
	r.object = alert_gpu_obj("0000:01:00.0", 1);
	tally_check(mon_async_check(&r, why, sizeof(why)) == 0,
	    "record: a hand-off alert about its GPU");
	r = g; r.code = ALERT_GPU_RESET; r.object = ALERT_GPU_OBJ_INDEX | 17;
	tally_check(fails_check(&r, "object"),
	    "refused: a GPU index past the box's DEV_MAX");
	r = g; r.code = ALERT_GPU_NOT_GIVEN; r.object = 1;
	tally_check(mon_async_check(&r, why, sizeof(why)) == 0,
	    "record: a VM's GPU not given, about its slot");
	r = g; r.code = ALERT_GPU_NOT_GIVEN;
	r.object = MONITOR_MAX_SESSIONS + 1;
	tally_check(fails_check(&r, "object"),
	    "refused: a VM's GPU alert about a slot past the last");
	r = g; r.code = ALERT_GPU_LOST; r.object = ALERT_GPU_OBJ_INDEX | 1;
	tally_check(fails_check(&r, "object"),
	    "refused: a VM's GPU alert about a GPU, not a slot");
	r = g; r.code = ALERT_NET_OOM; r.object = 320;
	tally_check(mon_async_check(&r, why, sizeof(why)) == 0,
	    "record: the net VM out of memory, about its limit in MiB");
	r.object = 0;
	tally_check(fails_check(&r, "object"),
	    "refused: the net VM out of memory at a limit of 0");
	r = g; r.count = 0;
	tally_check(fails_check(&r, "count"), "refused: count 0");
	r = g; r.count = 2;
	tally_check(fails_check(&r, "count"),
	    "refused: a count above 1 but for "
	    "ALERT_LOST");
	r = g; memset(r.name, 'a', sizeof(r.name));
	tally_check(fails_check(&r, "name unterminated"),
	    "refused: no NUL in the name");
	r = g; memset(r.name, 0, sizeof(r.name));
	tally_check(fails_check(&r, "name"),
	    "refused: an empty name: none is \".\"");
	r = g; r.name[0] = '.'; r.name[1] = '.';
	tally_check(fails_check(&r, "name"),
	    "refused: not a session's name, not none");
	r = g; r.name[sizeof(r.name) - 1] = 'x';
	tally_check(fails_check(&r, "name padding"),
	    "refused: a byte after the NUL");
	memset(&r, 0, sizeof(r));
	tally_check(fails_check(&r, "code"), "refused: a zeroed record");
	r = g; r.code = 0; r.name[0] = '\x1b';
	tally_check(mon_async_check(&r, why, sizeof(why)) == -1 &&
	    strchr(why, '\x1b') == NULL && strstr(why, "#00000000") != NULL,
	    "refused: the reason names the check and fields, never the name");
}

/* A monitor's end on a fresh pair, and the compositor's in *comp. */
static void
monitor(struct mon_async *m, int *comp)
{
	int	sv[2];

	pair(sv);
	mon_async_init(m, sv[0]);
	*comp = sv[1];
}

static void
test_raise(void)
{
	struct mon_async	m;
	struct mon_async_rec	out[MON_ASYNC_BURST];
	size_t			n, sent, refused = 0;
	int			comp, ended = 0, i, fd;

	monitor(&m, &comp);
	mon_async_raise(&m, ALERT_END_CRASH, 3, "work", T0);
	n = take(comp, out, MON_ASYNC_BURST, &refused, &ended);
	tally_check(n == 1 && out[0].code == ALERT_END_CRASH &&
	    out[0].object == 3 && out[0].count == 1 &&
	    strcmp(out[0].name, "work") == 0 && m.lost == 0,
	    "raise: one alert, read as sent");
	mon_async_raise(&m, ALERT_GPU_RESET, alert_gpu_obj("0000:01:00.0", 1),
	    NULL, T0);
	n = take(comp, out, MON_ASYNC_BURST, &refused, &ended);
	tally_check(n == 1 && refused == 0 && out[0].code == ALERT_GPU_RESET &&
	    out[0].object == 0x00000100U &&
	    strcmp(out[0].name, MON_ASYNC_NAME_NONE) == 0,
	    "raise: a GPU's alert, its address the object, read as sent");
	tally_check(take(comp, out, MON_ASYNC_BURST, &refused, &ended) == 0 &&
	    ended == 0 && refused == 0,
	    "read: none waiting ends the burst, the channel open");

	/* Fill the socket: however many it takes, not a count assumed. */
	for (sent = 0; sent < 1000000 && m.lost == 0; sent++)
		mon_async_raise(&m, ALERT_END_CRASH, 3, "work", T0);
	tally_check(m.lost == 1 && m.worst == ALERT_END_CRASH && m.fd != -1 &&
	    m.unsaid == 0 && m.said_ms == T0,
	    "raise: a full socket drops, counts, and logs by its code");
	mon_async_raise(&m, ALERT_END_HOSTILE, 3, "work", T0 + 10);
	mon_async_raise(&m, ALERT_END_CRASH, 3, "work", T0 + 20);
	tally_check(m.lost == 3 && m.worst == ALERT_END_HOSTILE &&
	    m.unsaid == 2 &&
	    m.said_ms == T0,
	    "raise: drops summed, the worst kept, their lines held a second");
	mon_async_pass(&m, T0 + 999);
	tally_check(m.lost == 3 && m.unsaid == 2,
	    "pass: still full, the count kept and not yet said");
	mon_async_pass(&m, T0 + 1000);
	tally_check(m.lost == 3 && m.unsaid == 0 && m.said_ms == T0 + 1000,
	    "pass: a second on, the held drops are said");

	/* Room again: one ALERT_LOST says them all. */
	tally_check(drain(comp) == sent - 1,
	    "read: every alert that went, taken");
	mon_async_pass(&m, T0 + 1100);
	ended = 0;
	n = take(comp, out, MON_ASYNC_BURST, &refused, &ended);
	tally_check(m.lost == 0 && n == 1 &&
	    out[0].code == ALERT_LOST && out[0].count == 3 &&
	    out[0].object == ALERT_END_HOSTILE &&
	    strcmp(out[0].name, MON_ASYNC_NAME_NONE) == 0,
	    "pass: room, and ALERT_LOST tells the count and the worst lost");
	mon_async_pass(&m, T0 + 1200);
	tally_check(take(comp, out, MON_ASYNC_BURST, &refused, &ended) == 0,
	    "pass: nothing lost, nothing sent");

	/* Told, the worst starts again: the next loss names its own. */
	for (sent = 0; sent < 1000000 && m.lost == 0; sent++)
		mon_async_raise(&m, ALERT_END_CRASH, 3, "work", T0 + 1300);
	tally_check(m.lost == 1 && m.worst == ALERT_END_CRASH,
	    "raise: after an ALERT_LOST, a lesser loss is the worst");
	(void)drain(comp);
	mon_async_pass(&m, T0 + 1400);
	(void)drain(comp);

	/* The counts saturate; they never wrap to none. */
	m.lost = m.unsaid = UINT32_MAX - 1;
	fd = m.fd;
	(void)close(comp);
	for (i = 0; i < 3; i++)
		mon_async_raise(&m, ALERT_END_CRASH, 3, "work", T0 + 1300);
	tally_check(m.fd == -1 && fcntl(fd, F_GETFD) == -1 &&
	    m.lost == UINT32_MAX &&
	    m.unsaid == UINT32_MAX,
	    "raise: the compositor gone closes the end; counts saturate");
	mon_async_pass(&m, T0 + 1400);
	tally_check(m.lost == UINT32_MAX, "pass: a closed end sends nothing");
	mon_async_pass(&m, T0 + 2400);
	tally_check(m.unsaid == 0, "pass: and still says what it dropped");
}

/* stderr into a temporary file, until captured() reads it back. */
static FILE	*cap;
static int	 cap_saved = -1;

static void
capture(void)
{
	if ((cap = tmpfile()) == NULL)
		err(1, "tmpfile");
	(void)fflush(stderr);
	if ((cap_saved = dup(STDERR_FILENO)) == -1 ||
	    dup2(fileno(cap), STDERR_FILENO) == -1)
		err(1, "dup2");
}

static void
captured(char *buf, size_t len)
{
	size_t	n;

	(void)fflush(stderr);
	(void)dup2(cap_saved, STDERR_FILENO);
	(void)close(cap_saved);
	rewind(cap);
	n = fread(buf, 1, len - 1, cap);
	buf[n] = '\0';
	(void)fclose(cap);
}

/*
 * A raise whose send fails ENOBUFS (fail_call, in a child): a drop,
 * counted, the end kept -- not the compositor gone.
 */
static int
enobufs_drops(void)
{
	struct mon_async	m;
	pid_t			pid;
	int			st, comp;

	(void)fflush(stderr);
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		monitor(&m, &comp);
		if (fail_call(SYS_sendmsg, ENOBUFS) != 0)
			_exit(3);
		mon_async_raise(&m, ALERT_END_CRASH, 3, "work", T0);
		exit(m.fd != -1 && m.lost == 1 ? 0 : 1);
	}
	return (waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0);
}

static void
test_raise_edges(void)
{
	struct mon_async	m;
	struct mon_async_rec	out[1];
	size_t			refused = 0;
	int			comp, pv[2], ended = 0, fd;
	char			line[512];

	/* A record that cannot be packed is refused, never sent. */
	monitor(&m, &comp);
	mon_async_raise(&m, ALERT_END_CRASH, 3, "a/b", T0);
	mon_async_raise(&m, ALERT_SWMDATA_TWO, 3, NULL, T0);
	tally_check(take(comp, out, 1, &refused, &ended) == 0 && refused == 0 &&
	    m.lost == 0, "raise: a bad name, a dead end: refused, not sent");

	/* The compositor gone while alerts wait: the pass closes the end. */
	m.lost = 1;
	m.worst = ALERT_END_CRASH;
	(void)close(comp);
	fd = m.fd;
	mon_async_pass(&m, T0);
	tally_check(m.fd == -1 && fcntl(fd, F_GETFD) == -1 && m.lost == 1,
	    "pass: the compositor gone closes the end, the count kept");

	/* A worst that is no code (the invariant broken) is not sent. */
	monitor(&m, &comp);
	m.lost = 1;
	m.worst = 0;
	mon_async_pass(&m, T0);
	tally_check(take(comp, out, 1, &refused, &ended) == 0 && m.lost == 0,
	    "pass: an ALERT_LOST that does not pack is not sent, said once, "
	    "the count cleared");
	(void)close(comp);
	(void)close(m.fd);

	/*
	 * The compositor gone with alerts unread: the first send meets
	 * ECONNRESET, and closes the end as EPIPE does.
	 */
	monitor(&m, &comp);
	mon_async_raise(&m, ALERT_END_CRASH, 3, "work", T0);
	(void)close(comp);
	memset(out, 0, sizeof(out));
	errno = 0;
	tally_check(net_rec_send(m.fd, out, sizeof(out[0]), -1) == -1 &&
	    errno == ECONNRESET, "the kernel: unread alerts, a reset first");
	(void)close(m.fd);
	monitor(&m, &comp);
	mon_async_raise(&m, ALERT_END_CRASH, 3, "work", T0);
	(void)close(comp);
	fd = m.fd;
	mon_async_raise(&m, ALERT_END_CRASH, 3, "work", T0);
	tally_check(m.fd == -1 && fcntl(fd, F_GETFD) == -1 && m.lost == 1,
	    "raise: a reset closes the end, and counts the alert");

	/* An end never connected (ENOTCONN) is one gone, too. */
	if ((fd = socket(AF_UNIX, SOCK_SEQPACKET, 0)) == -1)
		err(1, "socket");
	mon_async_init(&m, fd);
	mon_async_raise(&m, ALERT_END_CRASH, 3, "work", T0);
	tally_check(m.fd == -1 && fcntl(fd, F_GETFD) == -1 && m.lost == 1,
	    "raise: an end not connected closes, and counts the alert");

	/* Another failure (not a socket) drops and counts, and goes on. */
	if (pipe(pv) != 0)
		err(1, "pipe");
	mon_async_init(&m, pv[1]);
	mon_async_raise(&m, ALERT_END_CRASH, 3, "work", T0);
	mon_async_pass(&m, T0 + 1);
	tally_check(m.fd == pv[1] && m.lost == 1,
	    "raise: any other failure drops and counts; the end stays");

	/* A drop's line at most once a second, and by its code. */
	mon_async_raise(&m, ALERT_END_CRASH, 3, "work", T0 + 999);
	tally_check(m.unsaid == 1 && m.said_ms == T0,
	    "raise: a drop within the second is held");
	capture();
	mon_async_raise(&m, ALERT_END_REBOOT, 3, "work", T0 + 1000);
	captured(line, sizeof(line));
	tally_check(m.unsaid == 0 && m.said_ms == T0 + 1000 && m.worst ==
	    ALERT_END_CRASH && strstr(line, "alert #02010004.00000003 dropped") != NULL,
	    "raise: a second on, the drop is said, by its own code");
	mon_async_pass(&m, T0 + 5000);
	tally_check(m.said_ms == T0 + 1000,
	    "pass: nothing held, no line, and the clock not moved");
	capture();
	mon_async_raise(&m, ALERT_END_CRASH, 3, "a/b", T0 + 5000);
	captured(line, sizeof(line));
	tally_check(strstr(line,
	    "alert refused: name (#02010003.00000003") != NULL,
	    "raise: a refusal is said with its reason");
	(void)close(pv[0]);
	(void)close(pv[1]);
	tally_check(enobufs_drops(), "raise: ENOBUFS drops and counts; the end "
	    "stays");
}

/*
 * The compositor's end c on fd, its last line said at said: a read at
 * now into out, stderr captured into line.
 */
static size_t
take_said(int fd, uint64_t said_at, uint64_t now, struct mon_async_rec *out,
    size_t max, int *ended, char *line, size_t len)
{
	struct mon_async	c;
	size_t			n;

	mon_async_init(&c, fd);
	c.said_ms = said_at;
	capture();
	n = mon_async_read(&c, out, max, now, ended);
	captured(line, len);
	return (n);
}

static void
test_read(void)
{
	struct mon_async_rec	good, bad, out[MON_ASYNC_BURST];
	struct mon_async	c;
	size_t			n, refused = 0;
	int			sv[2], pv[2], ended = 0, i;
	char			shortrec[4] = { 1, 2, 3, 4 }, line[512], c1;

	pair(sv);
	(void)pack(&good, ALERT_END_CRASH, 2, 1, "work");
	bad = good;
	bad.object = 0;
	(void)net_rec_send(sv[0], &good, sizeof(good), -1);
	(void)net_rec_send(sv[0], &bad, sizeof(bad), -1);
	(void)net_rec_send(sv[0], shortrec, sizeof(shortrec), -1);
	(void)net_rec_send(sv[0], &good, sizeof(good), -1);
	n = take(sv[1], out, MON_ASYNC_BURST, &refused, &ended);
	tally_check(n == 2 && refused == 2 && ended == 0,
	    "read: a bad record and a short one refused, counted, held "
	    "within the second, the good taken");
	(void)net_rec_send(sv[0], shortrec, sizeof(shortrec), -1);
	n = take_said(sv[1], 0, T0, out, MON_ASYNC_BURST, &ended, line,
	    sizeof(line));
	tally_check(n == 0 && strstr(line, "alerts: a record refused: not one "
	    "alert: its length or a control message; 1 since the last "
	    "line") != NULL,
	    "read: a refusal a second on is said, with its reason");
	(void)net_rec_send(sv[0], &bad, sizeof(bad), -1);
	n = take_said(sv[1], 0, T0, out, MON_ASYNC_BURST, &ended, line,
	    sizeof(line));
	tally_check(n == 0 && strstr(line,
	    "refused: object (#02010003.00000000 "
	    "count 1)") != NULL,
	    "read: the check's reason, by its fields, never the name");
	for (i = 0; i < MON_ASYNC_BURST + 1; i++)
		(void)net_rec_send(sv[0], &good, sizeof(good), -1);
	ended = 1;
	n = take(sv[1], out, MON_ASYNC_BURST, &refused, &ended);
	tally_check(n == MON_ASYNC_BURST && ended == 0,
	    "read: at most a burst a wakeup; the channel open says so");

	/* The monitor's end gone: what waits is read, then ours closed. */
	(void)net_rec_send(sv[0], &bad, sizeof(bad), -1);
	(void)close(sv[0]);
	mon_async_init(&c, sv[1]);
	c.said_ms = T0;
	capture();
	n = mon_async_read(&c, out, MON_ASYNC_BURST, T0, &ended);
	captured(line, sizeof(line));
	tally_check(n == 1 && ended == 1 && c.fd == -1 && c.unsaid == 0 &&
	    fcntl(sv[1], F_GETFD) == -1,
	    "read: what waits is read, then the monitor's end is gone, and "
	    "ours closed");
	tally_check(strstr(line,
	    "alerts: 1 held since the last line") != NULL &&
	    strstr(line, "alerts: the monitor's end is gone") != NULL,
	    "read: the held refusal is said before the end, and the end once");
	tally_check(mon_async_read(&c, out, MON_ASYNC_BURST, T0, &ended) == 0 &&
	    ended == 0, "read: a closed end reads nothing");

	/* On a pair that takes one, a descriptor is closed and refused. */
	if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_ON, sv) != 0)
		err(1, "net_rights_pair");
	/*
	 * The write end of a pipe, our copy closed: EOF on its read end
	 * proves the copy that came was closed too.
	 */
	if (pipe(pv) != 0 || fcntl(pv[0], F_SETFL, O_NONBLOCK) != 0)
		err(1, "pipe");
	(void)net_rec_send(sv[0], &good, sizeof(good), pv[1]);
	(void)close(pv[1]);
	n = take_said(sv[1], 0, T0, out, MON_ASYNC_BURST, &ended, line,
	    sizeof(line));
	tally_check(n == 0 && read(pv[0], &c1, 1) == 0 &&
	    strstr(line, "alerts: a record refused: a descriptor") != NULL,
	    "read: a record with a descriptor refused, the descriptor closed");
	(void)close(pv[0]);
	(void)close(sv[0]);
	(void)close(sv[1]);

	/* A read that fails otherwise (not a socket) ends it too. */
	if (pipe(sv) != 0)
		err(1, "pipe");
	tally_check(take(sv[0], out, 1, &refused, &ended) == 0 && ended == 1 &&
	    fcntl(sv[0], F_GETFD) == -1,
	    "read: any other failure ends it, and closes ours");
	(void)close(sv[1]);
}

int
main(void)
{
	tally_plan(81);
	fprintf(stderr, "=== mon_async ===\n");
	test_pair();
	tally_check(pair_refused(0),
	    "pair: the option refused: -1, ENOPROTOOPT, "
	    "nothing open");
	tally_check(pair_refused(1),
	    "pair: the shutdown refused: -1, its errno, "
	    "nothing open");
	test_record();
	test_raise();
	test_raise_edges();
	test_read();
	return (tally_done());
}
