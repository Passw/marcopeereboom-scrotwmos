/*
 * Copyright (c) 2026 Marco Peereboom <marco@scrotwmos.org>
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
 * lying_session — a session daemon that lies about a job (test_ctl.sh).
 *
 * Handshakes like a well-behaved daemon, waits for a SPAWN_JOB, then
 * answers it with what the compositor must refuse, by the word its name
 * ends in (a session's daemon takes no arguments): "other", output of a
 * job it was not given; "pastn", a chunk with bytes past its n; "twice",
 * two ends of the one job; "flood", output past its window, none of it
 * taken; "taken", stdin taken that was never sent.  The
 * compositor's only correct answer is to drop the session and end the
 * job lost.
 */

#include "lib/libbus/bus_conn.h"

#include <libgen.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	struct bus_conn	conn;
	struct bus_msg	msg;
	const char	*mode, *name;
	uint64_t	id = 0;
	int		i, fd = -1;

	(void)signal(SIGPIPE, SIG_IGN);

	for (i = 1; i < argc - 1; i++)
		if (strcmp(argv[i], "-f") == 0)
			fd = atoi(argv[i + 1]);
	if (fd < 0)
		return (1);
	name = basename(argv[0]);
	mode = strstr(name, "pastn") != NULL ? "pastn" :
	    strstr(name, "twice") != NULL ? "twice" :
	    strstr(name, "flood") != NULL ? "flood" :
	    strstr(name, "taken") != NULL ? "taken" : "other";

	bus_conn_init(&conn, fd, BUS_ROLE_SESSION);
	if (bus_conn_handshake_server(&conn) != 0)
		return (1);
	while (id == 0) {
		if (bus_conn_recv(&conn, &msg) != 0)
			return (1);
		if (msg.hdr.type == BUS_MSG_SPAWN_JOB)
			id = msg.u.spawn_job.id;
	}

	memset(&msg, 0, sizeof(msg));
	if (strcmp(mode, "flood") == 0) {
		/*
		 * Output with no regard for what was taken: 64 windows, far
		 * more than a client that does not read takes in its
		 * queue and its socket.
		 */
		msg.hdr.type = BUS_MSG_SPAWN_OUT;
		msg.hdr.len = sizeof(msg.u.spawn_out);
		msg.u.spawn_out.id = id;
		msg.u.spawn_out.fd = STDOUT_FILENO;
		msg.u.spawn_out.n = BUS_SPAWN_CHUNK;
		memset(msg.u.spawn_out.data, 'f', BUS_SPAWN_CHUNK);
		for (i = 0; i < 64 * BUS_SPAWN_WINDOW / BUS_SPAWN_CHUNK &&
		    bus_conn_send(&conn, &msg) == 0; i++)
			;
	} else if (strcmp(mode, "taken") == 0) {
		/* Stdin taken that it was never sent. */
		msg.hdr.type = BUS_MSG_SPAWN_IN_TAKEN;
		msg.hdr.len = sizeof(msg.u.spawn_in_taken);
		msg.u.spawn_in_taken.id = id;
		msg.u.spawn_in_taken.n = 1;
	} else if (strcmp(mode, "twice") == 0) {
		msg.hdr.type = BUS_MSG_SPAWN_EXIT;
		msg.hdr.len = sizeof(msg.u.spawn_exit);
		msg.u.spawn_exit.id = id;
		(void)bus_conn_send(&conn, &msg);
	} else {
		msg.hdr.type = BUS_MSG_SPAWN_OUT;
		msg.hdr.len = sizeof(msg.u.spawn_out);
		msg.u.spawn_out.id = strcmp(mode, "other") == 0 ? id + 1000 :
		    id;
		msg.u.spawn_out.fd = STDOUT_FILENO;
		msg.u.spawn_out.n = 1;
		msg.u.spawn_out.data[0] = 'x';
		/* Past n: the bus's validator refuses it, so written raw. */
		if (strcmp(mode, "pastn") == 0) {
			msg.u.spawn_out.data[5] = 'y';
			msg.hdr.seq = conn.send_seq++;
			(void)write(fd, &msg, sizeof(msg.hdr) + msg.hdr.len);
			msg.hdr.type = 0;
		}
	}
	if (msg.hdr.type != 0)
		(void)bus_conn_send(&conn, &msg);

	/* Stay alive: the compositor must drop us, not wait us out. */
	for (;;)
		(void)pause();
}
