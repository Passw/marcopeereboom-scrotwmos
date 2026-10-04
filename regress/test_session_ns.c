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
 * test_session_ns — namespace launch + bus communication test.
 *
 * Launches scrotwmd inside a namespace via session_launch(),
 * then talks to it over the socketpair bus fd from the host.
 *
 * Requires CAP_SYS_ADMIN (run with sudo).
 *
 * Usage: sudo test_session_ns <rootfs_path>
 */

#define _GNU_SOURCE

#include "lib/libsession/session.h"
#include "regress/root_store.h"
#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"

#include <err.h>
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

/* The session, once launched: every exit, an errx included, ends it. */
static pid_t		 live_pid = -1;
static const char	*live_name;

static void
end_session(void)
{
	if (live_pid <= 0)
		return;
	(void)session_kill(live_pid, 0, 1000, NULL);
	(void)session_cleanup(live_name);
	live_pid = -1;
}

static int
have_cap_sys_admin(void)
{
	pid_t	pid;
	int	status;

	pid = fork();
	if (pid < 0)
		return (0);
	if (pid == 0) {
		if (unshare(CLONE_NEWUTS) == 0)
			_exit(0);
		_exit(1);
	}
	if (waitpid(pid, &status, 0) < 0)
		return (0);
	return (WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/*
 * Send a surface lifecycle + shutdown sequence over the bus.
 */
static void
run_bus_test(struct bus_conn *conn)
{
	struct bus_msg	msg;
	int		shm_fd = -1;

	/*
	 * scrotwmd's first word after the handshake is SHM_CREATE, with
	 * its memfd; a ping before it reads that, not the PONG.
	 */
	if (bus_conn_recv_fd(conn, &msg, &shm_fd) != 0 ||
	    msg.hdr.type != BUS_MSG_SHM_CREATE || shm_fd < 0)
		errx(1, "no SHM_CREATE after the handshake");
	(void)close(shm_fd);
	printf("SHM_CREATE received\n");

	/* Ping. */
	if (bus_conn_ping(conn) != 0)
		errx(1, "ping failed");
	printf("PING -> PONG ok\n");

	/* Surface create. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CREATE;
	msg.hdr.len = sizeof(msg.u.surface_create);
	msg.u.surface_create.surface_id = 1;
	msg.u.surface_create.width = 1920;
	msg.u.surface_create.height = 1080;
	msg.u.surface_create.format = BUS_FMT_ARGB8888;
	if (bus_conn_send(conn, &msg) != 0)
		errx(1, "send SURFACE_CREATE failed");
	printf("SURFACE_CREATE 1 1920x1080 sent\n");

	/* Surface damage. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_DAMAGE;
	msg.hdr.len = sizeof(msg.u.surface_damage);
	msg.u.surface_damage.surface_id = 1;
	msg.u.surface_damage.x = 0;
	msg.u.surface_damage.y = 0;
	msg.u.surface_damage.w = 640;
	msg.u.surface_damage.h = 480;
	if (bus_conn_send(conn, &msg) != 0)
		errx(1, "send SURFACE_DAMAGE failed");
	printf("SURFACE_DAMAGE 1 0,0 640x480 sent\n");

	/* Shutdown. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	if (bus_conn_send(conn, &msg) != 0)
		errx(1, "send SHUTDOWN failed");
	printf("SHUTDOWN sent\n");
}

int
main(int argc, char *argv[])
{
	struct session_config	cfg;
	struct bus_conn		conn;
	const char		*rootfs;
	char			 store[SESSION_PATH_MAX];
	pid_t			pid;
	int			status;

	if (argc < 2) {
		fprintf(stderr, "usage: %s <rootfs_path>\n", argv[0]);
		return (1);
	}
	rootfs = argv[1];

	if (!have_cap_sys_admin()) {
		printf("SKIP: no CAP_SYS_ADMIN (run with sudo)\n");
		return (0);
	}

	printf("=== session namespace test ===\n");

	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "nstest";
	cfg.rootfs = rootfs;
	/* A tree it was given: bound in the roots' store (root_store.h). */
	if (strcmp(rootfs, "/") != 0) {
		if (root_store_bind(rootfs, "tree", store, sizeof(store)) != 0)
			return (1);
		cfg.rootfs = store;
	}
	cfg.socket_path = "/unused";	/* socketpair, not filesystem socket */
	cfg.daemon_path = "/bin/scrotwmd";
	cfg.gpu = 0;
	cfg.net = SESSION_NET_NONE;
	cfg.nmounts = 0;

	printf("launching session '%s' (rootfs=%s)...\n",
	    cfg.name, cfg.rootfs);
	pid = session_launch(&cfg);
	if (pid < 0)
		errx(1, "session_launch failed");
	live_pid = pid;
	live_name = cfg.name;
	if (atexit(end_session) != 0) {
		end_session();
		errx(1, "atexit");
	}
	printf("session launched, pid=%d, bus_fd=%d\n",
	    (int)pid, cfg.bus_fd);

	/*
	 * Handshake over the socketpair.  The fd is blocking, so
	 * bus_conn_handshake_client will block until the daemon
	 * execs and reaches its recv loop.
	 */
	bus_conn_init(&conn, cfg.bus_fd, BUS_ROLE_COMPOSITOR);
	if (bus_conn_handshake_client(&conn) != 0)
		errx(1, "handshake failed");
	printf("handshake ok (peer v%llu.%llu)\n",
	    (unsigned long long)conn.peer_major,
	    (unsigned long long)conn.peer_minor);

	run_bus_test(&conn);
	(void)close(cfg.bus_fd);

	/* Wait for session to exit. */
	status = session_wait(pid);
	if (status < 0)
		err(1, "session_wait");

	if (WIFEXITED(status))
		printf("session exited status=%d\n", WEXITSTATUS(status));
	else
		printf("session killed signal=%d\n", WTERMSIG(status));

	live_pid = -1;
	(void)session_cleanup(cfg.name);

	printf("=== PASS ===\n");
	return (0);
}
