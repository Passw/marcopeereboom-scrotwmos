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


/* A stream to a session, a window at most (wl_relay.h). */

#include "bin/swm-wl/wl_relay.h"
#include "lib/libbus/bus_msg.h"

#include <stdlib.h>
#include <string.h>

size_t
relay_held(const struct relay *r)
{
	return (r->len - r->off);
}

/*
 * What passes may be a password (a copy out of a disposable): no copy
 * of it is left in freed memory.  The buffer is the window's, made once
 * and never grown, wiped when let go.
 */
static void
relay_wipe(struct relay *r)
{
	if (r->buf != NULL) {
		explicit_bzero(r->buf, BUS_SPAWN_WINDOW);
		free(r->buf);
	}
	r->buf = NULL;
	r->off = r->len = 0;
}

int
relay_put(struct relay *r, const uint8_t *data, size_t n)
{
	if (r->end || relay_held(r) + n > BUS_SPAWN_WINDOW)
		return (-1);
	if (n == 0) {
		r->end = true;
		return (0);
	}
	if (r->buf == NULL && (r->buf = malloc(BUS_SPAWN_WINDOW)) == NULL)
		return (-1);
	if (r->off > 0) {
		memmove(r->buf, r->buf + r->off, relay_held(r));
		r->len -= r->off;
		r->off = 0;
		explicit_bzero(r->buf + r->len, BUS_SPAWN_WINDOW - r->len);
	}
	memcpy(r->buf + r->len, data, n);
	r->len += n;
	return (0);
}

bool
relay_ready(const struct relay *r)
{
	if (r->closed)
		return (false);
	if (relay_held(r) > 0)
		return (r->flight < BUS_SPAWN_WINDOW);
	return (r->end);
}

size_t
relay_next(const struct relay *r, const uint8_t **data)
{
	size_t	n = relay_held(r);

	if (n > BUS_SPAWN_WINDOW - r->flight)
		n = BUS_SPAWN_WINDOW - r->flight;
	if (n > BUS_SPAWN_CHUNK)
		n = BUS_SPAWN_CHUNK;
	*data = r->buf + r->off;
	return (n);
}

void
relay_sent(struct relay *r, size_t n)
{
	r->off += n;
	r->flight += n;
	if (n == 0)
		r->closed = true;
	if (r->off == r->len && r->buf != NULL) {
		explicit_bzero(r->buf, r->len);
		r->off = r->len = 0;
	}
}

int
relay_taken(struct relay *r, uint64_t n)
{
	if (n > r->flight)
		return (-1);
	r->flight -= n;
	return (0);
}

void
relay_free(struct relay *r)
{
	relay_wipe(r);
	memset(r, 0, sizeof(*r));
}
