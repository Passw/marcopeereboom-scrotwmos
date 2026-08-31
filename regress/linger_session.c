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
 * linger_session — the session pid dies, the bus does not.
 *
 * Handshakes, forks a child that holds the bus fd open, then the
 * session pid exits 7.  The compositor gets a SIGCHLD with no
 * hangup: the only path that deterministically exercises the sweep's
 * reaped-pid stamp (bus_session_pid_reaped) — a plain kill closes
 * the fd first and the destroy's own waitpid wins instead.  The
 * child drains the bus until EOF so teardown, whenever it comes,
 * releases it; it never outlives the compositor's close.
 */

#include "lib/libbus/bus_conn.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	struct bus_conn	conn;
	struct pollfd	pfd;
	uint8_t		buf[256];
	ssize_t		n;
	pid_t		pid;
	int		i, fd = -1;

	(void)signal(SIGPIPE, SIG_IGN);

	for (i = 1; i < argc - 1; i++) {
		if (strcmp(argv[i], "-f") == 0) {
			fd = atoi(argv[i + 1]);
			break;
		}
	}
	if (fd < 0)
		return (1);

	bus_conn_init(&conn, fd, BUS_ROLE_SESSION);
	if (bus_conn_handshake_server(&conn) != 0)
		return (1);

	pid = fork();
	if (pid < 0)
		return (1);
	if (pid == 0) {
		/* Child: hold the bus open, drain it, die on EOF. */
		for (;;) {
			pfd.fd = fd;
			pfd.events = POLLIN;
			pfd.revents = 0;
			if (poll(&pfd, 1, -1) < 0)
				continue;
			n = read(fd, buf, sizeof(buf));
			if (n == 0)
				_exit(0);
			if (n < 0 && errno != EINTR && errno != EAGAIN)
				_exit(0);
		}
	}

	/* Session pid exits nonzero: SIGCHLD with no hangup. */
	_exit(7);
}
