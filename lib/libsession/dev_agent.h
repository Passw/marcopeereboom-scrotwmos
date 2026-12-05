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
 * dev_agent -- dev.vm's PID 1 on its bus, a uevent or a message at a time:
 * it says each USB device its sysfs has (DEV_USB) and each one removed
 * (DEV_GONE), carries out the compositor's AUTH, and sends the events of its
 * input devices (DEV_INPUT).  It decides nothing and keeps nothing: the
 * devices are its sysfs's, the policy the dom0's.  Each reads under sysroot,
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
 * Its on lets in the device's interfaces, a network adapter's HID ones
 * never; a write that fails puts the device out whole.  1 when *out is
 * to be sent; 0 for nothing, an AUTH refused (no such device, another
 * id, a write that failed), said; -1 for any other message, one that is
 * not valid or names no port, or a device let in part that does not go
 * out again, which ends the bus.
 */
int	dev_agent_msg(const char *sysroot, const struct bus_msg *in,
	    struct bus_msg *out, void (*say)(const char *));

/*
 * A kernel uevent of an input event node of a USB device (DEVNAME
 * input/eventN, DEVPATH under a root hub): its node, /dev/input/eventN,
 * into node; 1 for its add, 2 for its remove, 0 for any other uevent or
 * input, the VM's own power button among them.
 */
int	dev_agent_input_node(const char *buf, size_t n, char *node, size_t len);

/*
 * The events of the USB input devices, an INPUT at a time: *out begun
 * with no event (dev_agent_input_init), then each evdev event added: a
 * key or a button pressed or released, a motion or a wheel kept, any
 * other dropped (a key's repeat: the compositor repeats its own), a
 * frame's end kept, an empty one's dropped.  1 when *out is to be sent
 * now, at a frame's end or full; then begun again.
 */
void	dev_agent_input_init(struct bus_msg *out);
int	dev_agent_input_add(struct bus_msg *out, uint16_t type, uint16_t code,
	    int32_t value);

/*
 * The network link ifname under sysroot: DEV_LINK_PORT when its driver
 * is virtio-net (the VMM's, its switch port), DEV_LINK_USB when it sits
 * under a root hub (an adapter), DEV_LINK_NONE for any other or none.
 */
#define DEV_LINK_NONE	0
#define DEV_LINK_PORT	1
#define DEV_LINK_USB	2
int	dev_agent_link(const char *sysroot, const char *ifname);

/*
 * The adapter ifname's DEV_LINK into out: its MAC mac, carrier 1 when
 * carrier, its speed from sysroot's class/net/ifname/speed (0 when
 * unread, unknown or past BUS_DEV_LINK_MBPS).  ifname NULL: no adapter,
 * all zeros.
 */
void	dev_agent_link_rec(const char *sysroot, const char *ifname,
	    const uint8_t mac[BUS_DEV_LINK_MAC], int carrier,
	    struct bus_dev_link *out);

#endif /* _DEV_AGENT_H_ */
