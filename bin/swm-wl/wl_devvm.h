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
 * wl_devvm.h -- dev.vm's USB devices as its bus says them:
 * a table the compositor keeps of each device's
 * last DEV_USB, which F7 lists, and empties when the bus closes.  dev.vm
 * is hostile: what it says is a claim, held to the bus's bounds and to
 * a port's name, never a decision.  No compositor in it
 * (regress/test_dev_agent.c).
 */

#ifndef SWM_WL_DEVVM_H
#define SWM_WL_DEVVM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lib/libbus/bus_msg.h"

#define DEVVM_USBS	32	/* devices held; one more refused, said */

/*
 * The devices, each its last DEV_USB, and whether the monitor was asked
 * if it is kept (DEVICE CHECK), once, at its arrival.
 */
struct devvm_usbs {
	struct bus_dev_usb	d[DEVVM_USBS];
	bool			asked[DEVVM_USBS];
	size_t			n;
};

/*
 * A message from dev.vm into t: a DEV_USB its device's state, added or
 * replaced by its port; a DEV_GONE its device out.  What changed --
 * a device come, gone, authorized or not, refused -- said in line ("" for
 * nothing): never a string of the device's, which is dev.vm's to make
 * up.  2 when a USB added a device, 1 when t changed else, 0 when not
 * (a GONE of none, a USB past DEVVM_USBS); -1 for any other message, or
 * one not valid or that names no port: the bus ends.
 */
int	devvm_take(struct devvm_usbs *t, const struct bus_msg *m, char *line,
	    size_t len);

/*
 * The AUTH for u, a device devvm_take took, into *out: its port, its id,
 * on (1) or off (0).
 */
void	devvm_auth(const struct bus_dev_usb *u, int on, struct bus_msg *out);

/*
 * The device in t at u's port while it is still u: its attributes and
 * strings, every field of its stamp, the same (authorized may differ).
 * A record the monitor judged is acted on only if its device is still
 * there.  NULL else.
 */
const struct bus_dev_usb	*devvm_same(const struct devvm_usbs *t,
				    const struct bus_dev_usb *u);

#endif /* SWM_WL_DEVVM_H */
