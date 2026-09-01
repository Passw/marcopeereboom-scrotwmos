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

/* Minimal harness: be the monitor for one client, then exit. */
#include "lib/libsession/seat.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	int	lfd, cfd;

	(void)argc; (void)argv;
	lfd = seat_server_listen((uid_t)atoi(getenv("SEAT_UID")),
	    (gid_t)atoi(getenv("SEAT_GID")));
	if (lfd == -1) {
		perror("listen");
		return (1);
	}
	printf("ready\n");
	fflush(stdout);
	cfd = seat_server_accept(lfd);
	if (cfd == -1) {
		perror("accept");
		return (1);
	}
	while (seat_server_dispatch(cfd) == 0)
		;
	seat_server_reset();
	return (0);
}
