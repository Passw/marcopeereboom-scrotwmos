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
 * wl_f7.h -- F7's words (wl_panel.c samples and draws): the list's rows,
 * its keys (wl_fscreen.h), the remove and accept popups, and the USB
 * device detail: Enter on a USB row opens it, Esc goes back.  The detail's
 * lines, a label each, are read from a sysfs root once on open.  No
 * compositor in any of it (regress/test_f7_detail.c, test_fscreen.c).
 * wl_panel.c asks the monitor for a device's stamp and draws.
 */

#ifndef SWM_WL_F7_H
#define SWM_WL_F7_H

#include "bin/swm-wl/wl_fscreen.h"
#include "lib/libbus/bus_msg.h"		/* struct bus_dev_usb */

#include <limits.h>			/* NAME_MAX */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define F7_DLINES	32
#define F7_DCOLS	160
#define F7_DLABEL	PANEL_STATUS_W	/* a label's bytes */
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
 * d's lines from sysroot: port, id, firmware, maker, product, serial
 * (each "-" if none; not read unless f7_detail_safe), speed and USB
 * version, class, each interface (class, driver, nodes), power, who uses
 * it (take, ntake: the compositor's inputs), state (removed: F7 put it
 * out), its stamp (kept: F7_KEPT*), time plugged in.
 */
void	f7_detail_fill(struct f7_detail *, const char *,
	    const struct f7_take *, int, bool, int);
/*
 * d's lines of dev.vm's device u, as its bus said it: the lines its
 * record has (port, id, firmware, maker, product, serial, class), where it
 * is, its state and its stamp; none of sysfs's, which is dev.vm's.  u
 * NULL: gone.
 */
void	f7_detail_fill_vm(struct f7_detail *, const struct bus_dev_usb *, bool,
	    int);
/* Line idx of d into raw: from 1 a line each; 0, the keys line's, "". */
void	f7_detail_line(const struct f7_detail *, int, char *, size_t);

/*
 * The list's rows, each table's header and row; no '>' but on a USB
 * row, which Enter opens.  Its status lines are panel_status's.
 */
void	f7_in_head(char *, size_t);
/* An input: its state, kind, USB port or "-", and name. */
void	f7_in_row(char *, size_t, const char *, const char *, const char *,
	    const char *);
void	f7_usb_head(char *, size_t);
/* A USB device: its port, vendor, product, state and class words. */
void	f7_usb_row(char *, size_t, const char *, unsigned int, unsigned int,
	    const char *, const char *);
void	f7_out_head(char *, size_t);
/* An output: name, make and model, w x h at Hz, scale, the focus's. */
void	f7_out_row(char *, size_t, const char *, const char *, int, int,
	    int, double, bool);
/*
 * Input node sysname's USB port from sysroot ("1-2", its device's path
 * through sysfs), into buf; "-" when not on USB.
 */
void	f7_input_port(const char *, const char *, char *, size_t);

/*
 * port's classes as words onto buf, from sysroot: its own, else, class 00
 * or ef, each interface descriptor's, every configuration's, each once,
 * as the kernel cached them at enumeration (no lock); "unknown" none.
 * Each one a bit of seen, by its code (F7_HAS).
 */
#define F7_CLASSES	96	/* the words' bytes */
#define F7_SEEN		32	/* 256 classes, a bit each */
#define F7_HAS(seen, c)	(((seen)[(c) / 8] >> ((c) % 8)) & 1)
#define F7_SET(seen, c)	((seen)[(c) / 8] |= (unsigned char)(1 << (c) % 8))
void	f7_classes(const char *, const char *, char *, size_t,
	    unsigned char [F7_SEEN]);

/*
 * F7's own keys (wl_fscreen.h), on the list and on a device opened.  The
 * list's state: a scan runs; one could start; the row selected is
 * blocked, or accepted.
 */
extern const struct panel_keys	f7_keys_list, f7_keys_open;
#define F7_S_SCAN	PANEL_S_OWN(0)
#define F7_S_CAN_SCAN	PANEL_S_OWN(1)
#define F7_S_BLOCKED	PANEL_S_OWN(2)
#define F7_S_ACCEPTED	PANEL_S_OWN(3)

/*
 * d's or a's popup on a USB device: the port and id it was asked of, the
 * monitor refusing another id there; its words in its own buffers.
 */
struct f7_ask {
	char			port[NAME_MAX + 1];
	uint32_t		id;		/* vendor << 16 | product */
	bool			accept;
	char			ask[64];
	char			what[128];	/* id and classes: the facts */
	char			says[2 * F7_DSTR + 16];	/* its own words */
	char			cost[F7_DCOLS];
	struct panel_popup	p;
};

/*
 * a's words for removing (accept false) or accepting port, as sysroot has
 * it, the id id drawn: what it is, what it says, what it stops in use,
 * and a CAUTION, a disk's or a keyboard's.  Its answer the caller's.
 * 0, or -1 for no such port.
 */
int	f7_ask_fill(struct f7_ask *, const char *, const char *, uint32_t,
	    const struct f7_take *, int, bool);
/*
 * a's words for dev.vm's device u, the id id drawn, from its record:
 * class by interface is none read before it binds, so it can be a
 * keyboard, and its CAUTION says so.
 */
void	f7_ask_fill_vm(struct f7_ask *, const struct bus_dev_usb *, uint32_t,
	    bool);

#endif /* SWM_WL_F7_H */
