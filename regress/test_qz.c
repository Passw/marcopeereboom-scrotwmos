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
 * test_qz -- the guest's quiesce rules (lib/libsession/qz.h): a freeze
 * on the monitor's word, answered with its nonce; one freeze held
 * however often asked; the thaw on the monitor's word, after
 * QZ_HOLD_MS, on a clock gone back, or when the monitor is gone; a
 * failed freeze answered not frozen; a message not the monitor's never
 * answered.
 */

#include "lib/libsession/qz.h"
#include "tally.h"

#include <stdio.h>
#include <string.h>

static int	nfreeze, nthaw, fail;

static int
fz(void *arg)
{
	(void)arg;
	nfreeze++;
	return (fail ? -1 : 0);
}

static int
th(void *arg)
{
	(void)arg;
	nthaw++;
	return (0);
}

static int	busy;

static int
lg(void *arg)
{
	(void)arg;
	return (busy ? -1 : 0);
}

static int	took_kind = -1;

static int
tk(void *arg, int kind)
{
	(void)arg;
	took_kind = kind;
	return (kind == QZ_DISK_FOREIGN ? QZ_TOOK_RAW : QZ_TOOK_MOUNTED);
}

static struct qz_msg
msg(uint8_t op, uint64_t nonce)
{
	struct qz_msg	m;

	memset(&m, 0, sizeof(m));
	m.op = op;
	m.nonce = nonce;
	return (m);
}

int
main(void)
{
	struct qz_guest	g;
	struct qz_msg	in, out;
	int		r, k;

	tally_plan(12);
	memset(&g, 0, sizeof(g));
	g.freeze = fz;
	g.thaw = th;

	in = msg(QZ_FREEZE, 0x1122334455667788ULL);
	r = qz_guest_take(&g, &in, 1000, &out);
	tally_check(r == 1 && out.op == QZ_FROZEN && out.val == 1 &&
	    out.nonce == in.nonce && nfreeze == 1 && g.frozen,
	    "a freeze: frozen, answered with its nonce");
	in = msg(QZ_FREEZE, 2);
	r = qz_guest_take(&g, &in, 1500, &out);
	tally_check(r == 1 && out.val == 1 && nfreeze == 1 &&
	    g.since_ms == 1000, "a second freeze: held, not frozen again");
	tally_check(qz_guest_tick(&g, 5000) == QZ_HOLD_MS - 4000 &&
	    nthaw == 0, "held: the tick says how long is left");
	in = msg(QZ_THAW, 3);
	r = qz_guest_take(&g, &in, 6000, &out);
	tally_check(r == 1 && out.op == QZ_THAWED && out.val == 1 &&
	    out.nonce == 3 && nthaw == 1 && !g.frozen,
	    "a thaw: thawed, answered was still frozen");
	r = qz_guest_take(&g, &in, 6100, &out);
	tally_check(r == 1 && out.val == 0 && nthaw == 1,
	    "a thaw not frozen: answered not, nothing thawed");

	in = msg(QZ_FREEZE, 4);
	(void)qz_guest_take(&g, &in, 20000, &out);
	tally_check(qz_guest_tick(&g, 20000 + QZ_HOLD_MS) == -1 &&
	    nthaw == 2 && !g.frozen, "held QZ_HOLD_MS: thawed by itself");
	(void)qz_guest_take(&g, &in, 30000, &out);
	tally_check(qz_guest_tick(&g, 100) == -1 && nthaw == 3,
	    "a clock gone back: thawed");
	(void)qz_guest_take(&g, &in, 40000, &out);
	qz_guest_gone(&g);
	tally_check(nthaw == 4 && !g.frozen, "the monitor gone: thawed");

	fail = 1;
	in = msg(QZ_FREEZE, 5);
	r = qz_guest_take(&g, &in, 50000, &out);
	in = msg(QZ_HELLO, 6);
	tally_check(r == 1 && out.val == 0 && !g.frozen &&
	    qz_guest_take(&g, &in, 50000, &out) == 0 &&
	    qz_guest_tick(&g, 60000) == -1 && nthaw == 4,
	    "a freeze that fails: answered not frozen; a hello not answered");

	/* The hot-plug slot let go: free, held, or no slot to look at. */
	in = msg(QZ_LETGO, 7);
	r = qz_guest_take(&g, &in, 70000, &out);
	k = r == 1 && out.op == QZ_LET && out.val == 0 && out.nonce == 7;
	g.letgo = lg;
	r = qz_guest_take(&g, &in, 70000, &out);
	k = k && r == 1 && out.val == 1;
	busy = 1;
	r = qz_guest_take(&g, &in, 70000, &out);
	tally_check(k && r == 1 && out.op == QZ_LET && out.val == 0,
	    "let go: 1 when no one holds the slot, 0 when one does or none is");

	/* A disk in the slot: whose said on, never while frozen. */
	in = msg(QZ_TAKE, 8);
	in.val = QZ_DISK_FRESH;
	r = qz_guest_take(&g, &in, 80000, &out);
	k = r == 1 && out.op == QZ_TOOK && out.val == QZ_TOOK_NONE &&
	    out.nonce == 8;
	g.take = tk;
	r = qz_guest_take(&g, &in, 80000, &out);
	k = k && r == 1 && out.val == QZ_TOOK_MOUNTED &&
	    took_kind == QZ_DISK_FRESH;
	in.val = QZ_DISK_FOREIGN;
	r = qz_guest_take(&g, &in, 80000, &out);
	k = k && out.val == QZ_TOOK_RAW && took_kind == QZ_DISK_FOREIGN;
	in.val = QZ_DISK_FRESH + 1;
	took_kind = -1;
	r = qz_guest_take(&g, &in, 80000, &out);
	tally_check(k && r == 1 && out.val == QZ_TOOK_NONE && took_kind == -1,
	    "take: the guest's answer passed on; none with no hook or a bad "
	    "kind");
	fail = 0;
	in = msg(QZ_FREEZE, 9);
	(void)qz_guest_take(&g, &in, 90000, &out);
	in = msg(QZ_TAKE, 10);
	in.val = QZ_DISK_OURS;
	r = qz_guest_take(&g, &in, 90000, &out);
	tally_check(g.frozen && r == 1 && out.op == QZ_TOOK &&
	    out.val == QZ_TOOK_NONE && took_kind == -1,
	    "take: refused while frozen, the hook not run");
	return (tally_done());
}
