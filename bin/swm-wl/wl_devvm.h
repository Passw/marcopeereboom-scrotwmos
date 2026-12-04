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
 * wl_devvm.h -- dev.vm's USB devices as its bus says them: a table the
 * compositor keeps of each device's last DEV_USB, which F7 lists, and
 * empties when the bus closes; and its input, translated (devvm_input).
 * dev.vm is hostile: what it says is a claim, held to the bus's bounds and
 * to a port's name, never a decision.  No compositor in it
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
 * The devices, each its last DEV_USB, whether the monitor was asked if it
 * is kept (DEVICE CHECK), once, at its arrival, and whether the dom0 told
 * dev.vm to let it in (devvm_grant), whatever dev.vm says of it since.
 */
struct devvm_usbs {
	struct bus_dev_usb	d[DEVVM_USBS];
	bool			asked[DEVVM_USBS];
	bool			granted[DEVVM_USBS];
	size_t			n;
};

/*
 * A message from dev.vm into t: a DEV_USB its device's state, added or
 * replaced by its port; a DEV_GONE its device out.  What changed --
 * a device come, gone, authorized or not, refused -- said in line ("" for
 * nothing): never a string of the device's, which is dev.vm's to make
 * up.  2 when a USB added a device, or another stamp at a port held (a
 * device come: not asked, not granted), 1 when t changed else, 0 when
 * not (a GONE of none, a USB past DEVVM_USBS); -1 for any other message,
 * or one not valid or that names no port: the bus ends.
 */
int	devvm_take(struct devvm_usbs *t, const struct bus_msg *m, char *line,
	    size_t len);

/*
 * The AUTH for u, a device devvm_take took, into *out: its port, its id,
 * on (1) or off (0).
 */
void	devvm_auth(const struct bus_dev_usb *u, int on, struct bus_msg *out);

/*
 * devvm_stamp_same: whether a and b are one device, every field of its
 * stamp the same: its port, attributes and strings (authorized may
 * differ).  devvm_same: the device in t at u's port while it is still u.
 * A record the monitor judged is acted on only if its device is still
 * there.  NULL else.
 */
bool	devvm_stamp_same(const struct bus_dev_usb *a,
	    const struct bus_dev_usb *b);
const struct bus_dev_usb	*devvm_same(const struct devvm_usbs *t,
				    const struct bus_dev_usb *u);

/*
 * The devices in t let in, ones the dom0 granted or dev.vm says are
 * authorized: their count, and with one not NULL the device when it is
 * the one, zeros else.  devvm_grant: u's device in t granted (on) or not.
 */
size_t	devvm_let_in(const struct devvm_usbs *t, struct bus_dev_usb *one);
void	devvm_grant(struct devvm_usbs *t, const struct bus_dev_usb *u, bool on);

/*
 * dev.vm's input (DEV_INPUT), a message at a time, as one keyboard and
 * one pointer: a key (evdev's code, below BTN_MISC or from KEY_OK up) to
 * key, a mouse button (BTN_LEFT to BTN_TASK) to button, any other button
 * dropped; REL_X and REL_Y summed into *mo till the frame's end, then one
 * motion if not 0; a wheel to axis (horizontal for REL_HWHEEL, its
 * detents); SYN_REPORT to frame.  The sums are held within
 * DEVVM_MOTION_MAX, and carried across messages: a frame split across
 * two.  0, or -1 for a message not an INPUT or not valid: the bus ends.
 */
#define DEVVM_BTN_MISC		0x100
#define DEVVM_BTN_LEFT		0x110
#define DEVVM_BTN_TASK		0x117
#define DEVVM_KEY_OK		0x160
#define DEVVM_MOTION_MAX	65536
struct devvm_motion {
	int32_t	dx, dy;
};
struct devvm_input_ops {
	void	(*key)(void *, uint32_t, bool);
	void	(*button)(void *, uint32_t, bool);
	void	(*motion)(void *, int32_t, int32_t);
	void	(*axis)(void *, bool, int32_t);
	void	(*frame)(void *);
};
int	devvm_input(const struct bus_msg *m, struct devvm_motion *mo,
	    const struct devvm_input_ops *ops, void *arg);

#endif /* SWM_WL_DEVVM_H */
