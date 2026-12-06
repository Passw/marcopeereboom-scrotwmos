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
 * A client of the control socket that asks nothing (test_ctl.sh): it
 * connects to $XDG_RUNTIME_DIR/ctl, says hello, says READY, and holds
 * the connection, idle, until it is killed or the compositor closes it.
 *
 * Usage: ctl_idle
 */

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_ctl.h"

#include <err.h>
#include <stdio.h>
#include <unistd.h>

int
main(void)
{
	struct bus_conn	conn;
	char		path[BUS_CTL_PATH_MAX];
	char		c;
	int		fd;

	if (bus_ctl_path(path, sizeof(path)) != 0)
		errx(1, "no XDG_RUNTIME_DIR");
	if ((fd = bus_ctl_connect(path)) < 0)
		err(1, "%s", path);
	bus_conn_init(&conn, fd, BUS_ROLE_CTL_CLIENT);
	if (bus_conn_handshake_client(&conn) != 0)
		errx(1, "%s: handshake failed", path);
	printf("READY\n");
	(void)fflush(stdout);
	/* Its end is the compositor's close, or a kill. */
	while (read(fd, &c, 1) > 0)
		;
	return (0);
}
