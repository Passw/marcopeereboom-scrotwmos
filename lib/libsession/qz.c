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

#include <sys/random.h>
#include <sys/socket.h>

#include <poll.h>
#include <string.h>
#include <time.h>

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
	case QZ_LETGO:
		out->op = QZ_LET;
		out->val = (uint8_t)(g->letgo != NULL &&
		    g->letgo(g->arg) == 0);
		return (1);
	case QZ_TAKE:
		/* Never while frozen: a mount or a mkfs would wait on it. */
		out->op = QZ_TOOK;
		out->val = g->take != NULL && !g->frozen &&
		    in->val <= QZ_DISK_FRESH ? (uint8_t)g->take(g->arg,
		    in->val) : QZ_TOOK_NONE;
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

static int64_t
qz_now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

int
qz_ask(int fd, uint8_t op, uint8_t val, uint8_t want, int wait_ms)
{
	struct qz_msg	m, a;
	struct pollfd	pfd;
	int64_t		end = qz_now_ms() + wait_ms, left;

	memset(&m, 0, sizeof(m));
	m.op = op;
	m.val = val;
	if (getrandom(&m.nonce, sizeof(m.nonce), 0) != sizeof(m.nonce))
		return (-1);
	while (recv(fd, &a, sizeof(a), MSG_DONTWAIT) > 0)
		continue;	/* a hello, or an answer too late: stale */
	if (send(fd, &m, sizeof(m), MSG_NOSIGNAL) != (ssize_t)sizeof(m))
		return (-1);
	while ((left = end - qz_now_ms()) > 0) {
		pfd.fd = fd;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, (int)left) <= 0)
			continue;
		if (recv(fd, &a, sizeof(a), MSG_DONTWAIT) != (ssize_t)sizeof(a))
			return (-1);	/* the VMM gone */
		if (a.op == want && a.nonce == m.nonce)
			return (a.val);
	}
	return (-1);
}

