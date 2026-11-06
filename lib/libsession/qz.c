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

/* The guest's quiesce rules (qz.h). */

#include "lib/libsession/qz.h"

#include <string.h>

static void
qz_thaw(struct qz_guest *g)
{
	if (g->frozen)
		(void)g->thaw(g->arg);
	g->frozen = 0;
}

int
qz_guest_take(struct qz_guest *g, const struct qz_msg *in, int64_t now_ms,
    struct qz_msg *out)
{
	memset(out, 0, sizeof(*out));
	out->nonce = in->nonce;
	switch (in->op) {
	case QZ_FREEZE:
		/* Frozen already (a freeze lost its thaw): it holds on. */
		if (!g->frozen && g->freeze(g->arg) == 0) {
			g->frozen = 1;
			g->since_ms = now_ms;
		}
		out->op = QZ_FROZEN;
		out->val = (uint8_t)g->frozen;
		return (1);
	case QZ_THAW:
		out->op = QZ_THAWED;
		out->val = (uint8_t)g->frozen;
		qz_thaw(g);
		return (1);
	default:
		return (0);
	}
}

int
qz_guest_tick(struct qz_guest *g, int64_t now_ms)
{
	if (!g->frozen)
		return (-1);
	if (now_ms - g->since_ms >= QZ_HOLD_MS || now_ms < g->since_ms) {
		qz_thaw(g);
		return (-1);
	}
	return ((int)(QZ_HOLD_MS - (now_ms - g->since_ms)));
}

void
qz_guest_gone(struct qz_guest *g)
{
	qz_thaw(g);
}
