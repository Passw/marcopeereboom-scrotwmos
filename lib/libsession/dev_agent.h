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

#ifndef _DEV_AGENT_H_
#define _DEV_AGENT_H_

/*
 * dev_agent -- dev.vm's PID 1 on its bus, a
 * uevent or a message at a time: it says each USB device its sysfs has
 * (DEV_USB) and each one removed (DEV_GONE), and carries out the
 * compositor's AUTH.  It decides nothing and keeps nothing: the devices
 * are its sysfs's, the policy the dom0's.  Each reads under sysroot,
 * /sys, so a fake tree in a test reads the same.
 */

#include <stddef.h>

#include "lib/libbus/bus_msg.h"

/*
 * The USB device at port under sysroot, as a DEV_USB, into *out, every
 * byte not set 0: 0, or -1 when port is no port's name, or its
 * attributes do not read as a valid USB says (bus_msg_validate_dev_usb).
 * A string it has none of is "".
 */
int	dev_agent_usb(const char *sysroot, const char *port,
	    struct bus_msg *out);

/*
 * A kernel uevent of n bytes: a USB device's add as its DEV_USB, its
 * remove as its DEV_GONE, into *out.  1 when *out is to be sent, 0 for
 * any other uevent, or a device that no longer reads.
 */
int	dev_agent_uevent(const char *sysroot, const char *buf, size_t n,
	    struct bus_msg *out);

/*
 * A message from the compositor: an AUTH carried out on the device at
 * its port while that is its id, then the device's DEV_USB into *out.
 * 1 when *out is to be sent; 0 for nothing, an AUTH refused (no such
 * device, another id, a write that failed), said; -1 for any other
 * message, or one that is not valid or names no port, which ends the bus.
 */
int	dev_agent_msg(const char *sysroot, const struct bus_msg *in,
	    struct bus_msg *out, void (*say)(const char *));

#endif /* _DEV_AGENT_H_ */
