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
 * Drive our seat server with the real libseat client.  A hand-rolled
 * mock would only prove we agree with ourselves; the whole point is
 * that the code wlroots links accepts what we send.
 */
#include "lib/libsession/seat.h"
#include "tally.h"

#include <sys/wait.h>
#include <libseat.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int	enabled;

static void
on_enable(struct libseat *seat, void *data)
{
	(void)seat; (void)data;
	enabled = 1;
}

static void
on_disable(struct libseat *seat, void *data)
{
	(void)data;
	libseat_disable_seat(seat);
}

static struct libseat_seat_listener listener = {
	.enable_seat = on_enable,
	.disable_seat = on_disable,
};

int
main(void)
{
	struct libseat	*seat;
	int		 fd = -1, id;

	tally_unplanned();
	seat = libseat_open_seat(&listener, NULL);
	if (!tally_check(seat != NULL, "real libseat opened our seat (%s)",
	    seat != NULL ? "ok" : strerror(errno)))
		return (tally_done());

	if (libseat_dispatch(seat, 1000) < 0)
		printf("  note: dispatch returned <0\n");
	tally_check(enabled, "seat enabled by our ENABLE_SEAT");

	id = libseat_open_device(seat, "/dev/dri/card0", &fd);
	if (tally_check(id >= 0, "got DRM fd %d via SCM_RIGHTS (id %d): %s", fd,
	    id, id >= 0 ? "ok" : strerror(errno)))
		tally_check(libseat_close_device(seat, id) >= 0,
		    "close_device accepted");

	tally_check(libseat_open_device(seat, "/etc/shadow", &fd) < 0,
	    "/etc/shadow refused through the protocol");

	libseat_close_seat(seat);
	return (tally_done());
}
