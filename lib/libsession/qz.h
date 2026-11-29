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
 * The quiesce of a VM session's disk before its point: the monitor and
 * the guest's PID 1 on port 2 of the VM's console, one message a packet
 * (the monitor's SOCK_SEQPACKET; the guest reads its port QZ_MSG_LEN
 * bytes at a time).  The guest's rules are here so a host test drives
 * them: it freezes on the monitor's word and thaws on its word,
 * QZ_HOLD_MS after it froze, or when the monitor is gone.  The same port
 * asks it to let the hot-plug slot's disk go: it says whether anyone in
 * the guest still holds it.
 */
#ifndef LIBSESSION_QZ_H
#define LIBSESSION_QZ_H

#include <stdint.h>

#define QZ_MSG_LEN	16
#define QZ_HELLO	1	/* guest: PID 1 is up and can freeze */
#define QZ_FREEZE	2	/* monitor: syncfs, FIFREEZE, answer */
#define QZ_FROZEN	3	/* guest: frozen (val 1) or not (val 0) */
#define QZ_THAW		4	/* monitor: FITHAW, answer */
#define QZ_THAWED	5	/* guest: was still frozen (val 1) or not */
#define QZ_LETGO	6	/* monitor: let the hot-plug slot's disk go */
#define QZ_LET		7	/* guest: no one holds it (val 1), or one does */

#define QZ_HOLD_MS	10000	/* the guest thaws by itself after this */
#define QZ_WAIT_MS	5000	/* the monitor waits this for QZ_FROZEN */

/* One message: its op, a value, and the nonce the answer echoes. */
struct qz_msg {
	uint8_t		op;
	uint8_t		val;
	uint8_t		pad[6];
	uint64_t	nonce;
};
_Static_assert(sizeof(struct qz_msg) == QZ_MSG_LEN, "qz_msg is the wire");

/* The guest's side: its freeze and thaw (0 done, -1 not), and state. */
struct qz_guest {
	int		(*freeze)(void *);
	int		(*thaw)(void *);
	int		(*letgo)(void *);	/* 0: the slot free, NULL none */
	void		*arg;
	int		 frozen;
	int64_t		 since_ms;	/* frozen at */
};

/*
 * The monitor's message in, at now: *out the answer to send, 1 when
 * there is one.  A message not the monitor's is dropped (0).
 */
int	qz_guest_take(struct qz_guest *, const struct qz_msg *in,
	    int64_t now_ms, struct qz_msg *out);
/* At now: thawed when held QZ_HOLD_MS.  The ms to wait, or -1 none. */
int	qz_guest_tick(struct qz_guest *, int64_t now_ms);
/* The monitor gone: thawed, if frozen. */
void	qz_guest_gone(struct qz_guest *);
/*
 * The monitor's side: op asked of the guest on fd under a nonce of its
 * own, the answer want with that nonce waited for wait_ms (a stale one
 * dropped).  Its value (0 or 1), or -1: no answer.
 */
int	qz_ask(int fd, uint8_t op, uint8_t want, int wait_ms);

#endif
