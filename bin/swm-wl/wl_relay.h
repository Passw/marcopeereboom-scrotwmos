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


#ifndef _WL_RELAY_H_
#define _WL_RELAY_H_

/*
 * A stream passed from one peer to a session, never more than
 * BUS_SPAWN_WINDOW held or out at once: a job's stdin from its client
 * (wl_ctl.c), an open's file from its session (wl_open.c).  What came
 * is held, buf[off..len); what the session was sent and has not taken
 * is flight; end, the source's last came; closed, the session was sent
 * its end, n 0.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct relay {
	uint8_t		*buf;
	size_t		 off, len;
	uint64_t	 flight;
	bool		 end, closed;
};

/* Bytes held. */
size_t	relay_held(const struct relay *);
/* n bytes that came, n 0 the end: 0, or -1 past its end or its window. */
int	relay_put(struct relay *, const uint8_t *data, size_t n);
/* Whether a chunk, or the end, may go now. */
bool	relay_ready(const struct relay *);
/* The next chunk's size, at most BUS_SPAWN_CHUNK; 0 the end. */
size_t	relay_next(const struct relay *, const uint8_t **data);
/* That chunk sent. */
void	relay_sent(struct relay *, size_t n);
/* n bytes the session took: 0, or -1 when it took more than it had. */
int	relay_taken(struct relay *, uint64_t n);
void	relay_free(struct relay *);

#endif /* _WL_RELAY_H_ */
