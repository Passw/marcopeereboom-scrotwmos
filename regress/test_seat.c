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
 * The seat server runs as root and parses input chosen by the
 * compositor — the one process in the tree that touches every byte a
 * Wayland client sends, and therefore the one we assume compromised.
 * These tests are mostly refusals.  A suite that proves the server
 * can open a GPU has proved the easy half.
 *
 * Anything that has to create a device node needs root.  Those cases
 * announce themselves as skips rather than quietly not running,
 * because a skipped refusal is an unproven refusal.
 */

#include "lib/libsession/seat.h"
#include "lib/libsession/seat_proto.h"

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int	tests, failures, skipped;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond) {
		printf("  PASS: %s\n", what);
	} else {
		failures++;
		printf("  FAIL: %s\n", what);
	}
}

static void
skip_note(const char *what)
{
	skipped++;
	printf("  SKIP: %s\n", what);
}

static int
have_root(void)
{
	return (geteuid() == 0);
}

/* ---------------------------------------------------------------- */
/* Path policy                                                       */
/* ---------------------------------------------------------------- */

static void
test_paths_refused(void)
{
	static const struct {
		const char	*path;
		const char	*why;
	} cases[] = {
	    { "/etc/shadow",		"outside any permitted prefix" },
	    { "/dev/mem",		"a device, but not ours" },
	    { "/dev/kvm",		"a device we deliberately do not serve" },
	    { "/dev/dri",		"the directory itself, no node" },
	    { "/dev/dri/",		"prefix with an empty node name" },
	    { "/dev/input",		"directory without separator" },
	    { "/dev/dri/../../etc/shadow", "traversal out of the prefix" },
	    { "/dev/input/../dri/card0", "traversal between prefixes" },
	    { "/dev/dri/sub/card0",	"a segment below the directory" },
	    { "/dev/input//event0",	"doubled separator" },
	    { "dev/dri/card0",		"relative path" },
	    { "",			"empty string" },
	    { "/",			"the root directory" },
	    { "/dev/dri/card0/",	"trailing separator on a node" },
	};
	size_t	i;
	int	fd, ok = 1;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		fd = seat_open_device(cases[i].path);
		if (fd != -1) {
			printf("    allowed '%s' (%s)\n", cases[i].path,
			    cases[i].why);
			(void)close(fd);
			ok = 0;
		}
	}
	check(ok, "every malformed or out-of-scope path is refused");
	check(seat_open_device(NULL) == -1, "a NULL path is refused");
}

/*
 * A node that does not exist, inside a directory that is permitted.
 * The refusal must come from open(2), and the errno must survive so
 * the client is told the truth rather than a blanket EACCES.
 */
static void
test_missing_node(void)
{
	int	fd;

	errno = 0;
	fd = seat_open_device("/dev/dri/card999");
	if (fd != -1) {
		(void)close(fd);
		check(0, "a nonexistent node is refused");
		return;
	}
	check(errno == ENOENT, "a nonexistent node fails with ENOENT");
}

/* ---------------------------------------------------------------- */
/* Object policy: what the descriptor turns out to be                */
/* ---------------------------------------------------------------- */

/*
 * The heart of the design.  Each of these has a legal name in a
 * permitted directory, so the path check passes and only fstat on
 * the opened descriptor can refuse them.
 */
static void
test_objects_refused(void)
{
	static const char	*link = "/dev/input/event9990";
	static const char	*plain = "/dev/input/event9991";
	static const char	*fifo = "/dev/input/event9992";
	static const char	*wrong = "/dev/input/event9993";
	static const char	*dir = "/dev/input/event9994";
	int			 fd, made;

	if (!have_root()) {
		skip_note("object policy needs root to plant the nodes");
		return;
	}

	/* A symlink pointing somewhere interesting. */
	(void)unlink(link);
	if (symlink("/etc/shadow", link) == 0) {
		fd = seat_open_device(link);
		if (fd != -1)
			(void)close(fd);
		check(fd == -1, "symlink to a non-device is refused");
		(void)unlink(link);
	} else
		skip_note("could not plant a symlink");

	/* A symlink pointing at a device we WOULD have allowed. */
	(void)unlink(link);
	if (symlink("/dev/dri/card0", link) == 0) {
		fd = seat_open_device(link);
		if (fd != -1)
			(void)close(fd);
		check(fd == -1,
		    "even a symlink to a real device is refused (O_NOFOLLOW)");
		(void)unlink(link);
	} else
		skip_note("could not plant a device symlink");

	/* A regular file wearing an event node's name. */
	(void)unlink(plain);
	made = open(plain, O_CREAT | O_WRONLY, 0600);
	if (made != -1) {
		(void)close(made);
		fd = seat_open_device(plain);
		if (fd != -1)
			(void)close(fd);
		check(fd == -1, "a regular file is refused");
		(void)unlink(plain);
	} else
		skip_note("could not plant a regular file");

	/* A FIFO: not a character device. */
	(void)unlink(fifo);
	if (mkfifo(fifo, 0600) == 0) {
		fd = seat_open_device(fifo);
		if (fd != -1)
			(void)close(fd);
		check(fd == -1, "a FIFO is refused");
		(void)unlink(fifo);
	} else
		skip_note("could not plant a FIFO");

	/*
	 * A real character device with the wrong major: /dev/null is
	 * major 1.  This is the case a path check can never catch and
	 * the whole reason the major is interrogated.
	 */
	(void)unlink(wrong);
	if (mknod(wrong, S_IFCHR | 0600, makedev(1, 3)) == 0) {
		fd = seat_open_device(wrong);
		if (fd != -1)
			(void)close(fd);
		check(fd == -1,
		    "a char device with the wrong major is refused");
		(void)unlink(wrong);
	} else
		skip_note("could not plant a wrong-major node");

	/* A directory with a node's name. */
	(void)rmdir(dir);
	if (mkdir(dir, 0700) == 0) {
		fd = seat_open_device(dir);
		if (fd != -1)
			(void)close(fd);
		check(fd == -1, "a directory is refused");
		(void)rmdir(dir);
	} else
		skip_note("could not plant a directory");
}

static void
test_real_device(void)
{
	struct stat	sb;
	int		fd;

	if (stat("/dev/dri/card0", &sb) != 0) {
		skip_note("no /dev/dri/card0 on this machine");
		return;
	}
	fd = seat_open_device("/dev/dri/card0");
	if (fd == -1) {
		skip_note("/dev/dri/card0 present but not openable");
		return;
	}
	check(fd >= 0, "a real DRM node is allowed");

	/* Parity with seatd: the descriptor must be non-blocking. */
	check((fcntl(fd, F_GETFL) & O_NONBLOCK) != 0,
	    "the descriptor handed out is non-blocking");
	check((fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0,
	    "the descriptor handed out is close-on-exec");
	(void)close(fd);
}

/* ---------------------------------------------------------------- */
/* Accept                                                            */
/* ---------------------------------------------------------------- */

/*
 * A client that connects to path and reads: 0 when the server spoke
 * a byte, 1 when it hung up (closed at accept).  Run as a child.  Once
 * connected, in the listener's queue, it closes ready when that is not
 * -1, so the parent knows its place in the queue.
 */
static int
peer_client(const char *path, int ready)
{
	struct sockaddr_un	sun;
	char			b;
	int			fd;

	if ((fd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0)
		return (2);
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	(void)strlcpy(sun.sun_path, path, sizeof(sun.sun_path));
	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0)
		return (2);
	if (ready != -1)
		(void)close(ready);
	return (read(fd, &b, 1) == 1 ? 0 : 1);
}

/*
 * The seat serves only the compositor's pid (doc/design-dom0-priority.md,
 * Rule 4): a client whose SO_PEERCRED pid is another is closed at accept,
 * a program of the same uid among them; the compositor's later connect
 * is served; once the compositor is reaped (peer -1), nothing is.
 */
static void
test_accept_peer(void)
{
	struct sockaddr_un	sun;
	char			dir[] = "/tmp/seatpeer.XXXXXX";
	char			path[sizeof(sun.sun_path)];
	pid_t			stranger, comp, late;
	int			lfd, fd, st, rp[2];
	char			b;

	if (mkdtemp(dir) == NULL) {
		check(0, "accept: mkdtemp");
		return;
	}
	(void)snprintf(path, sizeof(path), "%s/s", dir);
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	(void)strlcpy(sun.sun_path, path, sizeof(sun.sun_path));
	if ((lfd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0 ||
	    bind(lfd, (struct sockaddr *)&sun, sizeof(sun)) != 0 ||
	    listen(lfd, 4) != 0) {
		check(0, "accept: a listening socket");
		goto out;
	}

	/*
	 * A stranger of the same uid connects first: closed.  The
	 * compositor connects once the stranger is in the queue, its end of
	 * rp closed, so the stranger's is the first accepted.
	 */
	if (pipe(rp) != 0) {
		check(0, "accept: a pipe");
		(void)close(lfd);
		goto out;
	}
	if ((stranger = fork()) == 0) {
		(void)close(rp[0]);
		_exit(peer_client(path, rp[1]));
	}
	(void)close(rp[1]);
	while (read(rp[0], &b, 1) == -1 && errno == EINTR)
		;
	(void)close(rp[0]);
	if ((comp = fork()) == 0)
		_exit(peer_client(path, -1));
	fd = seat_server_accept(lfd, comp);
	check(fd == -1, "accept: a client not the compositor's pid is "
	    "refused");
	check(waitpid(stranger, &st, 0) == stranger && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 1, "accept: the stranger's socket is closed");
	fd = seat_server_accept(lfd, comp);
	check(fd >= 0 && write(fd, "s", 1) == 1,
	    "accept: the compositor's later connect is served");
	check(waitpid(comp, &st, 0) == comp && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0, "accept: the compositor reads the server");
	if (fd >= 0)
		(void)close(fd);

	/* The compositor reaped: peer -1, nothing matches. */
	if ((late = fork()) == 0)
		_exit(peer_client(path, -1));
	check(seat_server_accept(lfd, -1) == -1 &&
	    waitpid(late, &st, 0) == late && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 1, "accept: with no compositor, none served");
	(void)close(lfd);
out:
	(void)unlink(path);
	(void)rmdir(dir);
}

/* ---------------------------------------------------------------- */
/* Protocol                                                          */
/* ---------------------------------------------------------------- */

/*
 * Drive dispatch over a socketpair.  The server end gets the same
 * bounded wait the real accept path installs, so a test that sends a
 * short message cannot hang the suite either.
 */
static int
seat_pair(int *client, int *server)
{
	struct timeval	tv;
	int		sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return (-1);
	tv.tv_sec = 2;
	tv.tv_usec = 0;
	(void)setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	*client = sv[0];
	*server = sv[1];
	return (0);
}

/* Read a reply header, collecting any descriptor so it cannot leak. */
static int
seat_reply(int fd, uint16_t *opcode, int *passed_fd)
{
	struct seat_proto_header	hdr;
	struct msghdr			msg;
	struct cmsghdr			*cmsg;
	struct iovec			iov;
	union {
		char			buf[CMSG_SPACE(sizeof(int))];
		struct cmsghdr		align;
	} u;
	ssize_t				n;

	if (passed_fd != NULL)
		*passed_fd = -1;

	iov.iov_base = &hdr;
	iov.iov_len = sizeof(hdr);
	memset(&msg, 0, sizeof(msg));
	memset(&u, 0, sizeof(u));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = u.buf;
	msg.msg_controllen = sizeof(u.buf);

	n = recvmsg(fd, &msg, 0);
	if (n != (ssize_t)sizeof(hdr))
		return (-1);

	for (cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL;
	    cmsg = CMSG_NXTHDR(&msg, cmsg)) {
		if (cmsg->cmsg_level != SOL_SOCKET ||
		    cmsg->cmsg_type != SCM_RIGHTS)
			continue;
		if (passed_fd != NULL)
			memcpy(passed_fd, CMSG_DATA(cmsg), sizeof(int));
		else {
			int	junk;

			memcpy(&junk, CMSG_DATA(cmsg), sizeof(int));
			(void)close(junk);
		}
	}

	*opcode = hdr.opcode;
	/* Drain the body so the next read starts on a header. */
	if (hdr.size > 0) {
		char	body[512];
		size_t	want = hdr.size > sizeof(body) ?
		    sizeof(body) : hdr.size;

		if (read(fd, body, want) < 0)
			return (-1);
	}
	return (0);
}

static int
seat_put_header(int fd, uint16_t opcode, uint16_t size)
{
	struct seat_proto_header	hdr;

	hdr.opcode = opcode;
	hdr.size = size;
	return (write(fd, &hdr, sizeof(hdr)) == (ssize_t)sizeof(hdr) ?
	    0 : -1);
}

/*
 * Messages that are wrong in the ways a hostile client would make
 * them wrong.  Every one must end the conversation or draw an error;
 * none may open anything.
 */
static void
test_protocol_malformed(void)
{
	struct {
		const char	*what;
		uint16_t	 size;
		uint16_t	 path_len;
		const char	*path;
		size_t		 pathbytes;
	} cases[] = {
	    { "OPEN_DEVICE with a body too small for its own header",
	      1, 0, "", 0 },
	    { "OPEN_DEVICE whose path_len disagrees with size",
	      2 + 8, 99, "/dev/dri/card0", 8 },
	    { "OPEN_DEVICE with path_len of zero",
	      2, 0, "", 0 },
	    { "OPEN_DEVICE with an unterminated path",
	      2 + 4, 4, "card", 4 },
	};
	size_t	i;
	int	c, s, rv, ok = 1;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct seat_proto_open_device	body;

		if (seat_pair(&c, &s) != 0) {
			skip_note("socketpair unavailable");
			return;
		}
		body.path_len = cases[i].path_len;
		(void)seat_put_header(c, SEAT_CLIENT_OPEN_DEVICE,
		    cases[i].size);
		if (cases[i].size >= sizeof(body))
			(void)write(c, &body, sizeof(body));
		if (cases[i].pathbytes > 0)
			(void)write(c, cases[i].path, cases[i].pathbytes);

		rv = seat_server_dispatch(s);
		if (rv == 0) {
			/* Survivable only if it answered with an error. */
			uint16_t	op = 0;

			if (seat_reply(c, &op, NULL) != 0 ||
			    op != SEAT_SERVER_ERROR) {
				printf("    accepted: %s\n", cases[i].what);
				ok = 0;
			}
		}
		(void)close(c);
		(void)close(s);
		seat_server_reset();
	}
	check(ok, "malformed OPEN_DEVICE messages are refused");
}

static void
test_unknown_opcode(void)
{
	int	c, s, rv;

	if (seat_pair(&c, &s) != 0) {
		skip_note("socketpair unavailable");
		return;
	}
	(void)seat_put_header(c, 0x4242, 0);
	rv = seat_server_dispatch(s);
	check(rv == -1, "an unknown opcode ends the conversation");
	(void)close(c);
	(void)close(s);
}

static void
test_truncated_header(void)
{
	int	c, s, rv;
	char	half[2] = { 0, 0 };

	if (seat_pair(&c, &s) != 0) {
		skip_note("socketpair unavailable");
		return;
	}
	(void)write(c, half, sizeof(half));
	(void)close(c);
	rv = seat_server_dispatch(s);
	check(rv == -1, "a truncated header ends the conversation");
	(void)close(s);
}

static void
test_hangup(void)
{
	int	c, s, rv;

	if (seat_pair(&c, &s) != 0) {
		skip_note("socketpair unavailable");
		return;
	}
	(void)close(c);
	rv = seat_server_dispatch(s);
	check(rv == -1, "a client that hangs up ends the conversation");
	(void)close(s);
}

/*
 * OPEN_SEAT must be followed by ENABLE_SEAT unprompted.  wlroots will
 * not modeset an inactive session, so a server that names the seat
 * and stops there produces a black screen and no error.
 */
static void
test_open_seat_enables(void)
{
	uint16_t	op = 0;
	int		c, s;

	if (seat_pair(&c, &s) != 0) {
		skip_note("socketpair unavailable");
		return;
	}
	(void)seat_put_header(c, SEAT_CLIENT_OPEN_SEAT, 0);
	check(seat_server_dispatch(s) == 0, "OPEN_SEAT is answered");
	check(seat_reply(c, &op, NULL) == 0 && op == SEAT_SERVER_SEAT_OPENED,
	    "the answer is SEAT_OPENED");
	check(seat_reply(c, &op, NULL) == 0 && op == SEAT_SERVER_ENABLE_SEAT,
	    "ENABLE_SEAT follows without being asked");
	(void)close(c);
	(void)close(s);
}

static void
test_simple_opcodes(void)
{
	static const struct {
		uint16_t	send;
		uint16_t	expect;
		const char	*what;
	} cases[] = {
	    { SEAT_CLIENT_PING, SEAT_SERVER_PONG, "PING draws PONG" },
	    { SEAT_CLIENT_DISABLE_SEAT, SEAT_SERVER_SEAT_DISABLED,
	      "DISABLE_SEAT is acknowledged" },
	    { SEAT_CLIENT_CLOSE_SEAT, SEAT_SERVER_SEAT_CLOSED,
	      "CLOSE_SEAT is acknowledged" },
	    { SEAT_CLIENT_SWITCH_SESSION, SEAT_SERVER_ERROR,
	      "SWITCH_SESSION refuses rather than lying" },
	};
	size_t		i;
	uint16_t	op;
	int		c, s, ok = 1;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		if (seat_pair(&c, &s) != 0) {
			skip_note("socketpair unavailable");
			return;
		}
		op = 0;
		(void)seat_put_header(c, cases[i].send,
		    cases[i].send == SEAT_CLIENT_SWITCH_SESSION ? 4 : 0);
		if (cases[i].send == SEAT_CLIENT_SWITCH_SESSION) {
			int	vt = 2;

			(void)write(c, &vt, sizeof(vt));
		}
		if (seat_server_dispatch(s) != 0 ||
		    seat_reply(c, &op, NULL) != 0 || op != cases[i].expect) {
			printf("    wrong answer: %s (got %#x)\n",
			    cases[i].what, op);
			ok = 0;
		}
		(void)close(c);
		(void)close(s);
	}
	check(ok, "every simple opcode answers as documented");
}

/*
 * Closing a device twice must fail the second time.  If the id were
 * reusable or the slot were not cleared, the second close would free
 * a descriptor that by then belongs to something else.
 */
static void
test_double_close(void)
{
	struct seat_proto_close_device	body;
	struct seat_proto_open_device	req;
	struct stat			sb;
	static const char		*dev = "/dev/dri/card0";
	uint16_t			op = 0;
	int				c, s, passed = -1, id = -1;

	if (stat(dev, &sb) != 0) {
		skip_note("no DRM node to open twice");
		return;
	}
	if (seat_pair(&c, &s) != 0) {
		skip_note("socketpair unavailable");
		return;
	}

	req.path_len = (uint16_t)(strlen(dev) + 1);
	(void)seat_put_header(c, SEAT_CLIENT_OPEN_DEVICE,
	    (uint16_t)(sizeof(req) + req.path_len));
	(void)write(c, &req, sizeof(req));
	(void)write(c, dev, req.path_len);
	if (seat_server_dispatch(s) != 0) {
		skip_note("could not open the DRM node through the protocol");
		(void)close(c);
		(void)close(s);
		return;
	}
	if (seat_reply(c, &op, &passed) == 0 &&
	    op == SEAT_SERVER_DEVICE_OPENED) {
		check(passed >= 0, "a descriptor arrives with DEVICE_OPENED");
		if (passed >= 0)
			(void)close(passed);
		id = 1;
	} else
		check(0, "DEVICE_OPENED came back");

	body.device_id = id;
	(void)seat_put_header(c, SEAT_CLIENT_CLOSE_DEVICE, sizeof(body));
	(void)write(c, &body, sizeof(body));
	(void)seat_server_dispatch(s);
	(void)seat_reply(c, &op, NULL);
	check(op == SEAT_SERVER_DEVICE_CLOSED, "the first close succeeds");

	(void)seat_put_header(c, SEAT_CLIENT_CLOSE_DEVICE, sizeof(body));
	(void)write(c, &body, sizeof(body));
	(void)seat_server_dispatch(s);
	(void)seat_reply(c, &op, NULL);
	check(op == SEAT_SERVER_ERROR, "the second close is refused");

	(void)close(c);
	(void)close(s);
	seat_server_reset();
}

/*
 * The table is finite on purpose, and the limit is reachable by a
 * client that simply keeps asking.  Being told no must cost nothing:
 * the refusal has to close the descriptor it just opened, or a
 * client can exhaust root's file table by asking politely.
 */
static void
test_table_exhaustion(void)
{
	struct seat_proto_open_device	req;
	struct stat			sb;
	static const char		*dev = "/dev/dri/card0";
	uint16_t			op;
	int				c, s, passed, i;
	int				granted = 0, refused = 0, leaked = 0;

	if (stat(dev, &sb) != 0) {
		skip_note("no DRM node to exhaust the table with");
		return;
	}
	if (seat_pair(&c, &s) != 0) {
		skip_note("socketpair unavailable");
		return;
	}

	req.path_len = (uint16_t)(strlen(dev) + 1);
	for (i = 0; i < SEAT_MAX_SEAT_DEVICES + 2; i++) {
		(void)seat_put_header(c, SEAT_CLIENT_OPEN_DEVICE,
		    (uint16_t)(sizeof(req) + req.path_len));
		(void)write(c, &req, sizeof(req));
		(void)write(c, dev, req.path_len);
		if (seat_server_dispatch(s) != 0)
			break;

		op = 0;
		passed = -1;
		if (seat_reply(c, &op, &passed) != 0)
			break;
		if (op == SEAT_SERVER_DEVICE_OPENED) {
			granted++;
			if (passed < 0)
				leaked = 1;
			else
				(void)close(passed);
		} else if (op == SEAT_SERVER_ERROR) {
			refused++;
			/*
			 * A refusal must not carry a descriptor: if one
			 * arrives here the server opened the device and
			 * then forgot it.
			 */
			if (passed >= 0) {
				leaked = 1;
				(void)close(passed);
			}
		}
	}

	check(granted == SEAT_MAX_SEAT_DEVICES,
	    "the table grants exactly its capacity");
	check(refused > 0, "asking past capacity is refused");
	check(!leaked, "a refusal carries no descriptor");

	(void)close(c);
	(void)close(s);
	seat_server_reset();
}

/*
 * A client that announces a body and then says nothing must not park
 * root in read(2).  The monitor also answers session create and
 * destroy, so one stalled compositor would otherwise take the whole
 * session tree with it.
 */
static void
test_stalled_client_drops(void)
{
	time_t	start, elapsed;
	int	c, s, rv;

	if (seat_pair(&c, &s) != 0) {
		skip_note("socketpair unavailable");
		return;
	}
	(void)seat_put_header(c, SEAT_CLIENT_OPEN_DEVICE, 4096);

	start = time(NULL);
	rv = seat_server_dispatch(s);
	elapsed = time(NULL) - start;

	check(rv == -1, "a client that stalls mid-message is dropped");
	check(elapsed < 30, "root does not wait on it indefinitely");

	(void)close(c);
	(void)close(s);
}

/*
 * VT management.  The switch itself needs a console — VT_ACTIVATE
 * changes what is on the physical screen, so a test that called it
 * over ssh would yank the display out from under whoever is sitting
 * there.  What is provable here is everything up to that: that the
 * VT is taken only when named, that the console is put into the mode
 * the switch protocol requires, and that it is handed back intact.
 */
static void
test_vt_not_taken_unless_named(void)
{
	(void)unsetenv("SWM_VT");
	check(seat_vt_setup() == -1,
	    "no VT is taken when none was named");

	(void)setenv("SWM_VT", "", 1);
	check(seat_vt_setup() == -1, "an empty SWM_VT takes nothing");

	(void)setenv("SWM_VT", "0", 1);
	check(seat_vt_setup() == -1, "VT 0 is refused");
	(void)setenv("SWM_VT", "999", 1);
	check(seat_vt_setup() == -1, "an out-of-range VT is refused");
	(void)setenv("SWM_VT", "tty2", 1);
	check(seat_vt_setup() == -1, "a non-numeric SWM_VT is refused");
	(void)setenv("SWM_VT", "2x", 1);
	check(seat_vt_setup() == -1, "trailing junk is refused");
	(void)unsetenv("SWM_VT");
}

/*
 * Switching must refuse rather than pretend when no console was
 * taken: a silent success leaves the client believing the display
 * changed hands.
 */
static void
test_switch_refused_without_vt(void)
{
	(void)unsetenv("SWM_VT");
	errno = 0;
	check(seat_vt_switch(2) == -1, "switching without a VT is refused");
	check(errno == ENOSYS, "and says ENOSYS rather than something vague");
}

/*
 * Take a console nobody is looking at, confirm the kernel agrees we
 * asked to be consulted before switches, and give it back.  Taking a
 * background VT changes nothing on screen; only activating it would.
 */
static void
test_vt_setup_and_teardown(void)
{
	struct vt_mode	 mode;
	const char	*want;
	char		 buf[8], vtpath[32];
	int		 got, vtfd, kb, kb0;

	if (geteuid() != 0) {
		skip_note("taking a VT needs root");
		return;
	}
	want = getenv("SEAT_TEST_VT");
	if (want == NULL) {
		skip_note("set SEAT_TEST_VT to an unused console to test this");
		return;
	}
	(void)snprintf(buf, sizeof(buf), "%s", want);
	(void)setenv("SWM_VT", buf, 1);
	(void)snprintf(vtpath, sizeof(vtpath), "/dev/tty%s", buf);
	kb0 = -1;
	if ((vtfd = open(vtpath, O_RDWR | O_NOCTTY | O_CLOEXEC)) != -1) {
		(void)ioctl(vtfd, KDGKBMODE, &kb0);
		(void)close(vtfd);
	}

	got = seat_vt_setup();
	if (got == -1) {
		check(0, "the named VT is taken");
		(void)unsetenv("SWM_VT");
		return;
	}
	check(got == atoi(buf), "the named VT is the one taken");

	/*
	 * Ask the kernel what it thinks, rather than trusting that our
	 * ioctl returned zero.  VT_PROCESS is the whole mechanism: it
	 * is the difference between being consulted before a switch
	 * and being told after one.
	 */
	vtfd = open(vtpath, O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (vtfd == -1) {
		skip_note("could not reopen the VT to read its mode back");
	} else {
		memset(&mode, 0, sizeof(mode));
		check(ioctl(vtfd, VT_GETMODE, &mode) == 0 &&
		    mode.mode == VT_PROCESS,
		    "the kernel agrees it must ask before switching");
		kb = -1;
		check(ioctl(vtfd, KDGKBMODE, &kb) == 0 && kb == K_OFF,
		    "its keyboard is off: no key reaches the kernel's VT "
		    "handler");
		check(mode.relsig == seat_vt_relsig() &&
		    mode.acqsig == seat_vt_acqsig(),
		    "the signals it will use are the ones we handle");
		(void)close(vtfd);
	}

	check(seat_vt_relsig() != seat_vt_acqsig(),
	    "release and acquire are distinct signals");

	seat_vt_teardown();

	vtfd = open(vtpath, O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (vtfd != -1) {
		memset(&mode, 0, sizeof(mode));
		check(ioctl(vtfd, VT_GETMODE, &mode) == 0 &&
		    mode.mode == VT_AUTO,
		    "teardown gives the console back to the kernel");
		kb = -1;
		check(kb0 == -1 || (ioctl(vtfd, KDGKBMODE, &kb) == 0 &&
		    kb == kb0), "and its keyboard as it was");
		(void)close(vtfd);
	} else
		skip_note("could not reopen the VT after teardown");
	(void)unsetenv("SWM_VT");
}

int
main(void)
{
	printf("--- test_seat ---\n");
	if (!have_root())
		printf("  (not root: object-policy cases will skip)\n");

	test_paths_refused();
	test_missing_node();
	test_objects_refused();
	test_real_device();
	test_accept_peer();

	test_protocol_malformed();
	test_unknown_opcode();
	test_truncated_header();
	test_hangup();

	test_open_seat_enables();
	test_simple_opcodes();
	test_double_close();
	test_table_exhaustion();
	test_stalled_client_drops();

	test_vt_not_taken_unless_named();
	test_switch_refused_without_vt();
	test_vt_setup_and_teardown();

	seat_server_reset();
	printf("--- %d/%d passed, %d skipped ---\n", tests - failures, tests,
	    skipped);
	if (failures > 0)
		return (1);
	if (getenv("FAIL_ON_SKIP") != NULL &&
	    strcmp(getenv("FAIL_ON_SKIP"), "1") == 0 && skipped > 0) {
		printf("FAIL_ON_SKIP: %d case(s) did not run; that is the "
		    "failure\n", skipped);
		return (1);
	}
	return (0);
}
