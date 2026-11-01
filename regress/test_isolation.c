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
 * test_isolation — security guard tests for isolation properties.
 *
 * These tests verify that hardening measures are correctly applied:
 *   - SOCK_CLOEXEC on socketpair and socket
 *   - Sequence number validation (no seq=0 replay bypass)
 *   - Socket probe (live vs stale detection)
 *   - Socket permissions via umask
 *   - FD_CLOEXEC survives across bus_conn operations
 *
 * No special privileges required.
 */

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"
#include "lib/libsession/session.h"
#include "tally.h"

#include <errno.h>
#include <stdint.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lib/libcompat/strl.h"
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>


/* ------------------------------------------------------------------ */
/* SOCK_CLOEXEC tests                                                  */
/* ------------------------------------------------------------------ */

static void
test_socketpair_cloexec(void)
{
	int	sv[2], flags;

	fprintf(stderr, "\n-- SOCK_CLOEXEC on socketpair --\n");

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
		tally_check(0, "socketpair(SOCK_CLOEXEC) creation");
		return;
	}

	flags = fcntl(sv[0], F_GETFD);
	tally_check(flags != -1 && (flags & FD_CLOEXEC),
	    "sv[0] has FD_CLOEXEC set");

	flags = fcntl(sv[1], F_GETFD);
	tally_check(flags != -1 && (flags & FD_CLOEXEC),
	    "sv[1] has FD_CLOEXEC set");

	close(sv[0]);
	close(sv[1]);
}

static void
test_socket_cloexec(void)
{
	int	fd, flags;

	fprintf(stderr, "\n-- SOCK_CLOEXEC on socket --\n");

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		tally_check(0, "socket(SOCK_CLOEXEC) creation");
		return;
	}

	flags = fcntl(fd, F_GETFD);
	tally_check(flags != -1 && (flags & FD_CLOEXEC),
	    "socket has FD_CLOEXEC set");

	close(fd);
}

static void
test_cloexec_survives_bus_ops(void)
{
	int	sv[2], flags;

	fprintf(stderr, "\n-- FD_CLOEXEC survives bus_conn operations --\n");

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
		tally_check(0, "socketpair creation");
		return;
	}

	/*
	 * Verify that bus_conn_init and bus_conn_send/recv don't
	 * accidentally clear FD_CLOEXEC.
	 */
	{
		struct bus_conn	client, server;
		struct bus_msg	msg;
		pid_t		pid;
		int		status;

		pid = fork();
		if (pid < 0) {
			tally_check(0, "fork");
			close(sv[0]);
			close(sv[1]);
			return;
		}

		if (pid == 0) {
			close(sv[0]);
			bus_conn_init(&server, sv[1], BUS_ROLE_SESSION);
			if (bus_conn_handshake_server(&server) != 0)
				_exit(1);
			/* Check CLOEXEC after handshake. */
			flags = fcntl(sv[1], F_GETFD);
			if (flags == -1 || !(flags & FD_CLOEXEC))
				_exit(2);
			/* Receive one message and exit. */
			if (bus_conn_recv(&server, &msg) != 0)
				_exit(3);
			/* Check CLOEXEC after recv. */
			flags = fcntl(sv[1], F_GETFD);
			if (flags == -1 || !(flags & FD_CLOEXEC))
				_exit(4);
			close(sv[1]);
			_exit(0);
		}

		close(sv[1]);
		bus_conn_init(&client, sv[0], BUS_ROLE_COMPOSITOR);

		if (bus_conn_handshake_client(&client) != 0) {
			tally_check(0, "handshake");
			kill(pid, SIGTERM);
			waitpid(pid, NULL, 0);
			close(sv[0]);
			return;
		}

		/* Check CLOEXEC on client side after handshake. */
		flags = fcntl(sv[0], F_GETFD);
		tally_check(flags != -1 && (flags & FD_CLOEXEC),
		    "client fd CLOEXEC after handshake");

		/* Send a ping. */
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_PING;
		msg.hdr.len = 0;
		(void)bus_conn_send(&client, &msg);

		/* Check CLOEXEC on client side after send. */
		flags = fcntl(sv[0], F_GETFD);
		tally_check(flags != -1 && (flags & FD_CLOEXEC),
		    "client fd CLOEXEC after send");

		close(sv[0]);
		waitpid(pid, &status, 0);

		tally_check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "server fd CLOEXEC after handshake and recv");
	}
}

/* ------------------------------------------------------------------ */
/* Sequence validation tests                                           */
/* ------------------------------------------------------------------ */

/*
 * Helper: raw-write a bus_hdr to fd, bypassing bus_conn_send so we
 * can craft malicious sequences.  Only writes the header; callers
 * must pass len=0.
 */
static int
raw_send(int fd, uint32_t type, uint64_t seq, uint32_t len)
{
	struct bus_hdr	hdr;

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = type;
	hdr.seq = seq;
	hdr.len = len;

	if (write(fd, &hdr, sizeof(hdr)) != (ssize_t)sizeof(hdr))
		return (-1);
	return (0);
}

static void
test_seq_zero_replay(void)
{
	struct bus_conn	conn;
	struct bus_msg	msg;
	int		sv[2];

	fprintf(stderr, "\n-- seq=0 replay prevention --\n");

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		tally_check(0, "socketpair");
		return;
	}

	/*
	 * Set up conn as if handshake is done.
	 * After handshake, recv_started=0 and recv_seq=0.
	 * First recv sets recv_started=1.
	 */
	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;

	/* First message with seq=0 — should be accepted (first recv). */
	if (raw_send(sv[1], BUS_MSG_PING, 0, 0) != 0) {
		tally_check(0, "raw_send seq=0 first");
		close(sv[0]);
		close(sv[1]);
		return;
	}
	tally_check(bus_conn_recv(&conn, &msg) == 0,
	    "first msg seq=0 accepted");
	tally_check(conn.recv_started == 1,
	    "recv_started set after first msg");

	/* Second message with seq=0 — must be REJECTED. */
	if (raw_send(sv[1], BUS_MSG_PING, 0, 0) != 0) {
		tally_check(0, "raw_send seq=0 replay");
		close(sv[0]);
		close(sv[1]);
		return;
	}
	tally_check(bus_conn_recv(&conn, &msg) == -1,
	    "seq=0 replay rejected");

	close(sv[0]);
	close(sv[1]);
}

static void
test_seq_out_of_order(void)
{
	struct bus_conn	conn;
	struct bus_msg	msg;
	int		sv[2];

	fprintf(stderr, "\n-- out-of-order sequence rejection --\n");

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		tally_check(0, "socketpair");
		return;
	}

	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;

	/* First message: seq=5 (arbitrary start, accepted). */
	if (raw_send(sv[1], BUS_MSG_PING, 5, 0) != 0) {
		tally_check(0, "raw_send seq=5");
		close(sv[0]);
		close(sv[1]);
		return;
	}
	tally_check(bus_conn_recv(&conn, &msg) == 0,
	    "first msg seq=5 accepted");

	/* Second message: seq=6 (correct increment). */
	if (raw_send(sv[1], BUS_MSG_PING, 6, 0) != 0) {
		tally_check(0, "raw_send seq=6");
		close(sv[0]);
		close(sv[1]);
		return;
	}
	tally_check(bus_conn_recv(&conn, &msg) == 0,
	    "seq=6 accepted (correct increment)");

	/* Third message: seq=8 (skipped 7). */
	if (raw_send(sv[1], BUS_MSG_PING, 8, 0) != 0) {
		tally_check(0, "raw_send seq=8");
		close(sv[0]);
		close(sv[1]);
		return;
	}
	tally_check(bus_conn_recv(&conn, &msg) == -1,
	    "seq=8 rejected (skipped 7)");

	close(sv[0]);
	close(sv[1]);
}

static void
test_seq_duplicate(void)
{
	struct bus_conn	conn;
	struct bus_msg	msg;
	int		sv[2];

	fprintf(stderr, "\n-- duplicate sequence rejection --\n");

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		tally_check(0, "socketpair");
		return;
	}

	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;

	/* First message: seq=10. */
	if (raw_send(sv[1], BUS_MSG_PING, 10, 0) != 0) {
		tally_check(0, "raw_send seq=10");
		close(sv[0]);
		close(sv[1]);
		return;
	}
	tally_check(bus_conn_recv(&conn, &msg) == 0,
	    "seq=10 accepted");

	/* Second message: seq=11 (correct). */
	if (raw_send(sv[1], BUS_MSG_PING, 11, 0) != 0) {
		tally_check(0, "raw_send seq=11");
		close(sv[0]);
		close(sv[1]);
		return;
	}
	tally_check(bus_conn_recv(&conn, &msg) == 0,
	    "seq=11 accepted");

	/* Third message: seq=11 (duplicate replay). */
	if (raw_send(sv[1], BUS_MSG_PING, 11, 0) != 0) {
		tally_check(0, "raw_send seq=11 dup");
		close(sv[0]);
		close(sv[1]);
		return;
	}
	tally_check(bus_conn_recv(&conn, &msg) == -1,
	    "seq=11 duplicate rejected");

	close(sv[0]);
	close(sv[1]);
}

static void
test_seq_backward(void)
{
	struct bus_conn	conn;
	struct bus_msg	msg;
	int		sv[2];

	fprintf(stderr, "\n-- backward sequence rejection --\n");

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		tally_check(0, "socketpair");
		return;
	}

	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;

	if (raw_send(sv[1], BUS_MSG_PING, 100, 0) != 0) {
		tally_check(0, "raw_send seq=100");
		close(sv[0]);
		close(sv[1]);
		return;
	}
	tally_check(bus_conn_recv(&conn, &msg) == 0,
	    "seq=100 accepted");

	if (raw_send(sv[1], BUS_MSG_PING, 101, 0) != 0) {
		tally_check(0, "raw_send seq=101");
		close(sv[0]);
		close(sv[1]);
		return;
	}
	tally_check(bus_conn_recv(&conn, &msg) == 0,
	    "seq=101 accepted");

	/* Go backward. */
	if (raw_send(sv[1], BUS_MSG_PING, 99, 0) != 0) {
		tally_check(0, "raw_send seq=99");
		close(sv[0]);
		close(sv[1]);
		return;
	}
	tally_check(bus_conn_recv(&conn, &msg) == -1,
	    "seq=99 backward rejected");

	close(sv[0]);
	close(sv[1]);
}

/*
 * UINT64_MAX wraparound: seq wraps from UINT64_MAX to 0.
 * Unsigned arithmetic: UINT64_MAX + 1 == 0, so this must be accepted.
 * Guards against someone adding overflow protection that breaks wrap.
 */
static void
test_seq_wraparound(void)
{
	struct bus_conn	conn;
	struct bus_msg	msg;
	int		sv[2];

	fprintf(stderr, "\n-- UINT64_MAX sequence wraparound --\n");

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		tally_check(0, "socketpair");
		return;
	}

	bus_conn_init(&conn, sv[0], BUS_ROLE_COMPOSITOR);
	conn.handshake_done = 1;

	/* First message: seq=UINT64_MAX. */
	if (raw_send(sv[1], BUS_MSG_PING, UINT64_MAX, 0) != 0) {
		tally_check(0, "raw_send seq=UINT64_MAX");
		close(sv[0]);
		close(sv[1]);
		return;
	}
	tally_check(bus_conn_recv(&conn, &msg) == 0,
	    "seq=UINT64_MAX accepted");

	/* Wraparound: seq=0 follows UINT64_MAX. */
	if (raw_send(sv[1], BUS_MSG_PING, 0, 0) != 0) {
		tally_check(0, "raw_send seq=0 wrap");
		close(sv[0]);
		close(sv[1]);
		return;
	}
	tally_check(bus_conn_recv(&conn, &msg) == 0,
	    "seq=0 after UINT64_MAX wraps (accepted)");

	close(sv[0]);
	close(sv[1]);
}

/* ------------------------------------------------------------------ */
/* Socket probe tests                                                  */
/* ------------------------------------------------------------------ */

/*
 * Create a temporary socket path.  Returns a path in buf.
 */
static void
tmp_sock_path(char *buf, size_t len)
{
	snprintf(buf, len, "/tmp/test_isolation_%d.sock", (int)getpid());
}

static void
test_socket_probe_live(void)
{
	struct sockaddr_un	sun;
	int			fd;
	char			path[256];

	fprintf(stderr, "\n-- socket probe: live detection --\n");

	tmp_sock_path(path, sizeof(path));
	(void)unlink(path);

	/* Start a listener on the socket. */
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		tally_check(0, "socket");
		return;
	}

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	strlcpy(sun.sun_path, path, sizeof(sun.sun_path));

	if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
		tally_check(0, "bind");
		close(fd);
		return;
	}
	if (listen(fd, 1) != 0) {
		tally_check(0, "listen");
		close(fd);
		(void)unlink(path);
		return;
	}

	/*
	 * Now try to bind a second socket to the same path.
	 * It should get EADDRINUSE on bind.
	 * Then probe via connect — should succeed (live).
	 */
	{
		int	fd2, probe;

		fd2 = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		tally_check(fd2 >= 0, "second socket created");

		tally_check(bind(fd2, (struct sockaddr *)&sun,
		    sizeof(sun)) != 0 &&
		    errno == EADDRINUSE,
		    "second bind gets EADDRINUSE");

		/* Connect probe should succeed — listener is alive. */
		probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		tally_check(probe >= 0, "probe socket created");

		tally_check(connect(probe, (struct sockaddr *)&sun,
		    sizeof(sun)) == 0,
		    "connect probe succeeds (live listener)");

		close(probe);
		close(fd2);
	}

	close(fd);
	(void)unlink(path);
}

static void
test_socket_probe_stale(void)
{
	struct sockaddr_un	sun;
	int			fd, fd2, probe;
	char			path[256];

	fprintf(stderr, "\n-- socket probe: stale detection --\n");

	tmp_sock_path(path, sizeof(path));
	(void)unlink(path);

	/* Create and immediately close a listener — leaves stale socket. */
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		tally_check(0, "socket");
		return;
	}

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	strlcpy(sun.sun_path, path, sizeof(sun.sun_path));

	if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
		tally_check(0, "bind");
		close(fd);
		return;
	}
	if (listen(fd, 1) != 0) {
		tally_check(0, "listen");
		close(fd);
		(void)unlink(path);
		return;
	}

	/* Close the listener fd but leave the socket file. */
	close(fd);

	/* Socket file still exists but nobody is listening. */
	tally_check(access(path, F_OK) == 0,
	    "stale socket file exists");

	/* Try to bind — should get EADDRINUSE. */
	fd2 = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	tally_check(fd2 >= 0, "new socket created");

	tally_check(bind(fd2, (struct sockaddr *)&sun, sizeof(sun)) != 0 &&
	    errno == EADDRINUSE,
	    "bind on stale socket gets EADDRINUSE");

	/* Connect probe should fail — nobody is listening. */
	probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	tally_check(probe >= 0, "probe socket created");

	tally_check(connect(probe, (struct sockaddr *)&sun,
	    sizeof(sun)) != 0 && errno == ECONNREFUSED,
	    "connect probe fails ECONNREFUSED (stale)");

	close(probe);

	/* Reaping: unlink stale socket, rebind. */
	tally_check(unlink(path) == 0, "unlink stale socket");
	tally_check(bind(fd2, (struct sockaddr *)&sun, sizeof(sun)) == 0,
	    "rebind after reap succeeds");

	close(fd2);
	(void)unlink(path);
}

static void
test_socket_umask_permissions(void)
{
	struct sockaddr_un	sun;
	struct stat		st;
	mode_t			old_umask;
	int			fd;
	char			path[256];

	fprintf(stderr, "\n-- socket umask permissions --\n");

	tmp_sock_path(path, sizeof(path));
	(void)unlink(path);

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		tally_check(0, "socket");
		return;
	}

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	strlcpy(sun.sun_path, path, sizeof(sun.sun_path));

	/* Bind with restrictive umask like scrotwmd does. */
	old_umask = umask(0077);
	if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
		(void)umask(old_umask);
		tally_check(0, "bind");
		close(fd);
		return;
	}
	(void)umask(old_umask);

	tally_check(stat(path, &st) == 0,
	    "stat socket");
	tally_check((st.st_mode & 0777) == 0700,
	    "socket permissions are 0700 (owner only)");

	close(fd);
	(void)unlink(path);
}

/* ------------------------------------------------------------------ */
/* Config validation tests                                             */
/* ------------------------------------------------------------------ */

static void
test_config_validate_basics(void)
{
	struct session_config	cfg;
	char			errbuf[256];

	fprintf(stderr, "\n-- config validation --\n");

	/* NULL config. */
	tally_check(session_config_validate(NULL, errbuf, sizeof(errbuf)) == -1,
	    "NULL config rejected");

	/* Empty name. */
	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "";
	cfg.rootfs = SESSION_ROOTS_ROOT "/test";
	cfg.socket_path = "/sock";
	cfg.daemon_path = "/bin/daemon";
	cfg.net = SESSION_NET_NONE;
	tally_check(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "empty name rejected");

	/* Empty rootfs. */
	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "test";
	cfg.rootfs = "";
	cfg.socket_path = "/sock";
	cfg.daemon_path = "/bin/daemon";
	cfg.net = SESSION_NET_NONE;
	tally_check(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "empty rootfs rejected");

	/* Invalid net policy (0 = uninitialized). */
	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "test";
	cfg.rootfs = SESSION_ROOTS_ROOT "/test";
	cfg.socket_path = "/sock";
	cfg.daemon_path = "/bin/daemon";
	cfg.net = 0;
	tally_check(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "net=0 (uninitialized) rejected");

	/* Invalid net policy (out of range). */
	cfg.net = 99;
	tally_check(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "net=99 rejected");

	/* nmounts out of range. */
	cfg.net = SESSION_NET_NONE;
	cfg.nmounts = SESSION_MOUNTS_MAX + 1;
	tally_check(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "nmounts overflow rejected");

	cfg.nmounts = -1;
	tally_check(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "nmounts negative rejected");

	/* Valid config. */
	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "test";
	cfg.rootfs = SESSION_ROOTS_ROOT "/test";
	cfg.socket_path = "/sock";
	cfg.daemon_path = "/bin/daemon";
	cfg.net = SESSION_NET_NONE;
	cfg.nmounts = 0;
	tally_check(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "valid config accepted");
}

static void
test_config_validate_mounts(void)
{
	struct session_config	cfg;
	char			errbuf[256];

	fprintf(stderr, "\n-- config validation: mounts --\n");

	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "test";
	cfg.rootfs = SESSION_ROOTS_ROOT "/test";
	cfg.socket_path = "/sock";
	cfg.daemon_path = "/bin/daemon";
	cfg.net = SESSION_NET_NONE;
	cfg.nmounts = 1;

	/* Empty mount src. */
	cfg.mounts[0].src = "";
	cfg.mounts[0].dst = "/data";
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	tally_check(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "empty mount src rejected");

	/* Empty mount dst. */
	cfg.mounts[0].src = "/host/data";
	cfg.mounts[0].dst = "";
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	tally_check(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "empty mount dst rejected");

	/* Invalid mount flags (0 = uninitialized). */
	cfg.mounts[0].src = "/host/data";
	cfg.mounts[0].dst = "/data";
	cfg.mounts[0].flags = 0;
	tally_check(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "mount flags=0 (uninitialized) rejected");

	/* Invalid mount flags (garbage). */
	cfg.mounts[0].flags = 42;
	tally_check(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "mount flags=42 rejected");

	/* Valid mount (RO). */
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	tally_check(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "valid RO mount accepted");

	/* Valid mount (RW). */
	cfg.mounts[0].flags = SESSION_MOUNT_RW;
	tally_check(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == 0,
	    "valid RW mount accepted");
}

/* ------------------------------------------------------------------ */
/* FD inheritance tests                                                */
/* ------------------------------------------------------------------ */

/*
 * Verify that SOCK_CLOEXEC prevents fd leakage across exec.
 * Fork a child, exec /bin/sh -c 'test -e /proc/self/fd/<N>',
 * verify the CLOEXEC fd is NOT present.
 */
static void
test_cloexec_across_exec(void)
{
	pid_t	pid;
	int	status;
	int	sv[2];
	char	fdcheck[128];

	fprintf(stderr, "\n-- CLOEXEC prevents fd leak across exec --\n");

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
		tally_check(0, "socketpair");
		return;
	}

	snprintf(fdcheck, sizeof(fdcheck),
	    "test -e /proc/self/fd/%d", sv[1]);

	pid = fork();
	if (pid < 0) {
		tally_check(0, "fork");
		close(sv[0]);
		close(sv[1]);
		return;
	}

	if (pid == 0) {
		/*
		 * Child: close sv[0] (our end), keep sv[1] but
		 * it has CLOEXEC so exec should close it.
		 */
		close(sv[0]);
		execlp("/bin/sh", "sh", "-c", fdcheck, (char *)NULL);
		_exit(127);
	}

	close(sv[0]);
	close(sv[1]);

	waitpid(pid, &status, 0);

	/*
	 * /bin/sh -c 'test -e /proc/self/fd/N' exits 0 if fd exists,
	 * 1 if not.  We want it to NOT exist (CLOEXEC closed it).
	 */
	tally_check(WIFEXITED(status) && WEXITSTATUS(status) != 0,
	    "CLOEXEC fd not visible after exec");
}

/*
 * Verify that a non-CLOEXEC fd DOES leak (control test).
 */
static void
test_no_cloexec_leaks(void)
{
	pid_t	pid;
	int	status;
	int	sv[2];
	char	fdcheck[128];

	fprintf(stderr, "\n-- non-CLOEXEC fd leaks across exec (control) --\n");

	/* Create WITHOUT SOCK_CLOEXEC. */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		tally_check(0, "socketpair");
		return;
	}

	snprintf(fdcheck, sizeof(fdcheck),
	    "test -e /proc/self/fd/%d", sv[1]);

	pid = fork();
	if (pid < 0) {
		tally_check(0, "fork");
		close(sv[0]);
		close(sv[1]);
		return;
	}

	if (pid == 0) {
		close(sv[0]);
		execlp("/bin/sh", "sh", "-c", fdcheck, (char *)NULL);
		_exit(127);
	}

	close(sv[0]);
	close(sv[1]);

	waitpid(pid, &status, 0);

	/* Without CLOEXEC, the fd should exist in the child. */
	tally_check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "non-CLOEXEC fd IS visible after exec (control)");
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int
main(void)
{
	tally_unplanned();
	fprintf(stderr, "--- test_isolation ---\n");

	/* SOCK_CLOEXEC. */
	test_socketpair_cloexec();
	test_socket_cloexec();
	test_cloexec_survives_bus_ops();
	test_cloexec_across_exec();
	test_no_cloexec_leaks();

	/* Sequence validation. */
	test_seq_zero_replay();
	test_seq_out_of_order();
	test_seq_duplicate();
	test_seq_backward();
	test_seq_wraparound();

	/* Socket probe. */
	test_socket_probe_live();
	test_socket_probe_stale();
	test_socket_umask_permissions();

	/* Config validation. */
	test_config_validate_basics();
	test_config_validate_mounts();

	return (tally_done());
}
