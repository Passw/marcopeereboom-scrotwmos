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

#include <limits.h>			/* PATH_MAX */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lib/libcompat/strl.h"
#include "lib/libsession/dev_agent.h"
#include "lib/libsession/sysfs.h"

_Static_assert(BUS_DEV_PORT == SYS_USB_PORT, "a USB port's name");

/* The stamp's attributes, then its strings, in their order. */
static const char *const	dev_attr[BUS_DEV_ATTRS] = { "idVendor",
	"idProduct", "bcdDevice", "bDeviceClass", "bDeviceSubClass",
	"bDeviceProtocol" };
static const char *const	dev_str[BUS_DEV_STRS] = { "serial",
	"manufacturer", "product" };

int
dev_agent_usb(const char *sysroot, const char *port, struct bus_msg *out)
{
	struct bus_dev_usb	*u = &out->u.dev_usb;
	char			 dir[PATH_MAX], v[4];
	size_t			 i;

	memset(out, 0, sizeof(*out));
	if (!sys_usb_port_ok(port) || snprintf(dir, sizeof(dir),
	    "%s/bus/usb/devices/%s", sysroot, port) >= (int)sizeof(dir))
		return (-1);
	(void)strlcpy(u->port, port, sizeof(u->port));
	for (i = 0; i < BUS_DEV_ATTRS; i++)
		if (sys_line(dir, dev_attr[i], u->attr[i],
		    sizeof(u->attr[i])) != 0)
			return (-1);
	for (i = 0; i < BUS_DEV_STRS; i++)
		(void)sys_line(dir, dev_str[i], u->str[i], sizeof(u->str[i]));
	if (sys_line(dir, "authorized", v, sizeof(v)) != 0 ||
	    (strcmp(v, "0") != 0 && strcmp(v, "1") != 0))
		return (-1);
	u->authorized = v[0] == '1';
	if (bus_msg_validate_dev_usb(u) != 0)
		return (-1);
	out->hdr.type = BUS_MSG_DEV_USB;
	out->hdr.len = sizeof(*u);
	return (0);
}

int
dev_agent_uevent(const char *sysroot, const char *buf, size_t n,
    struct bus_msg *out)
{
	const char	*action, *p;

	if (strcmp(sys_uevent_field(buf, n, "SUBSYSTEM"), "usb") != 0 ||
	    strcmp(sys_uevent_field(buf, n, "DEVTYPE"), "usb_device") != 0 ||
	    (p = strrchr(sys_uevent_field(buf, n, "DEVPATH"), '/')) == NULL ||
	    !sys_usb_port_ok(++p))
		return (0);
	action = sys_uevent_field(buf, n, "ACTION");
	if (strcmp(action, "add") == 0)
		return (dev_agent_usb(sysroot, p, out) == 0);
	if (strcmp(action, "remove") != 0)
		return (0);
	memset(out, 0, sizeof(*out));
	(void)strlcpy(out->u.dev_gone.port, p, sizeof(out->u.dev_gone.port));
	out->hdr.type = BUS_MSG_DEV_GONE;
	out->hdr.len = sizeof(out->u.dev_gone);
	return (1);
}

int
dev_agent_msg(const char *sysroot, const struct bus_msg *in,
    struct bus_msg *out, void (*say)(const char *))
{
	const struct bus_dev_auth	*a = &in->u.dev_auth;
	char				 path[PATH_MAX], line[96];
	unsigned long			 vid, pid;

	if (in->hdr.type != BUS_MSG_DEV_AUTH ||
	    bus_msg_validate_dev_auth(a) != 0 || !sys_usb_port_ok(a->port))
		return (-1);
	if (dev_agent_usb(sysroot, a->port, out) != 0) {
		(void)snprintf(line, sizeof(line), "dev: %s: no such "
		    "device to authorize\n", a->port);
		say(line);
		return (0);
	}
	vid = strtoul(out->u.dev_usb.attr[BUS_DEV_VENDOR], NULL, 16);
	pid = strtoul(out->u.dev_usb.attr[BUS_DEV_PRODUCT], NULL, 16);
	if (vid != a->id >> 16 || pid != (a->id & 0xffff)) {
		(void)snprintf(line, sizeof(line), "dev: %s: %04lx:%04lx, not "
		    "the device to authorize\n", a->port, vid, pid);
		say(line);
		return (0);
	}
	if (snprintf(path, sizeof(path), "%s/bus/usb/devices/%s/authorized",
	    sysroot, a->port) >= (int)sizeof(path) ||
	    sys_put(path, a->on ? "1" : "0") != 0 ||
	    dev_agent_usb(sysroot, a->port, out) != 0) {
		(void)snprintf(line, sizeof(line), "dev: %s: authorized not "
		    "set to %d\n", a->port, (int)a->on);
		say(line);
		return (0);
	}
	(void)snprintf(line, sizeof(line), "dev: %s %04lx:%04lx %s\n", a->port,
	    vid, pid, a->on ? "authorized" : "no longer authorized");
	say(line);
	return (1);
}
