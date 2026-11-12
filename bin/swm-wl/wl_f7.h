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
 * wl_f7.h -- F7's USB device detail (wl_panel.c): Enter on a
 * USB row opens it, Esc goes back.  Its lines, a label each, read from a
 * sysfs root once on open, with no compositor in them
 * (regress/test_f7_detail.c).  wl_panel.c asks the monitor for its
 * stamp and draws.
 */

#ifndef SWM_WL_F7_H
#define SWM_WL_F7_H

#include <limits.h>			/* NAME_MAX */
#include <stdbool.h>
#include <stddef.h>

#define F7_DLINES	32
#define F7_DCOLS	160
#define F7_DLABEL	10
#define F7_DIFS		8	/* interfaces a line each; more counted */
#define F7_DSTR		48	/* a string descriptor's bytes shown */

/* The monitor's stamp of a device (HELPER_DEVICE_KEPT). */
#define F7_KEPT_UNREAD	(-1)	/* not asked: strings wait on a probe */
#define F7_KEPT_NONE	0
#define F7_KEPT		1

/* An input node the compositor was handed (its record, main.c). */
struct f7_take {
	const char	*sysname;	/* "event5" */
	bool		 refused, gone;
};

struct f7_detail {
	char	port[NAME_MAX + 1];	/* the device open; "" the list */
	char	l[F7_DLINES][F7_DCOLS];
	int	n;
};

/* A USB device's or interface's class (usb.org's base class codes). */
const char	*f7_class(unsigned int);
/* d opened on port (B-P, a hub's B-P.P...): 0, or -1 for no port. */
int	f7_detail_open(struct f7_detail *, const char *);
/*
 * Whether port's strings read without its lock waiting: unauthorized
 * (no probe runs) or its driver bound (its probe done).  A BadUSB
 * stretches a probe for seconds a transfer, with the lock held.
 */
bool	f7_detail_safe(const char *, const char *);
/*
 * d's lines from sysroot: port, ids, firmware, maker, product, serial
 * (each "-" if none; not read unless f7_detail_safe), speed and USB
 * version, class, each interface (class, driver, nodes), power,
 * autosuspend, who has it (take, ntake: the compositor's inputs), state
 * (removed: F7 put it out), its stamp (kept: F7_KEPT*), time connected.
 */
void	f7_detail_fill(struct f7_detail *, const char *,
	    const struct f7_take *, int, bool, int);
/* Line idx of d into raw: 0 its keys, then a line each. */
void	f7_detail_line(const struct f7_detail *, int, char *, size_t);

#endif /* SWM_WL_F7_H */
