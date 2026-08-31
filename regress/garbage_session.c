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
 * garbage_session — a session daemon that goes insane after saying
 * hello.
 *
 * Handshakes like a well-behaved daemon, then writes junk that can
 * never parse as a bus header and stays alive.  The compositor's only
 * correct answer is the recv-error funnel: same teardown as a hangup,
 * no livelock, no zombie session.  Nothing else in the suite drives
 * that path — a real crash closes the fd and takes the HANGUP road.
 */

#include "lib/libbus/bus_conn.h"

#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	struct bus_conn	conn;
	uint8_t		junk[64];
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

	memset(junk, 0xa5, sizeof(junk));
	(void)write(fd, junk, sizeof(junk));

	/* Stay alive: the compositor must drop us, not wait us out. */
	for (;;)
		(void)pause();
}
