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

#include <sys/stat.h>

#include <dirent.h>
#include <limits.h>			/* PATH_MAX */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>			/* readlink */

#include "lib/libcompat/strl.h"
#include "lib/libsession/dev_agent.h"
#include "lib/libsession/sysfs.h"

_Static_assert(BUS_DEV_PORT == SYS_USB_PORT, "a USB port's name");

/* An input event node's name, and its number's digits at most. */
#define DEV_EVENT		"input/event"
#define DEV_EVENT_LEN		(sizeof(DEV_EVENT) - 1)
#define DEV_EVENT_DIGITS	4

/* An interface's bInterfaceClass: HID's, the class usbhid binds. */
#define DEV_CLASS_HID		"03"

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

/*
 * name in dir, when it is an interface of port: its path into p, and 1
 * for one of HID's class, 0 for one of any other; -1 for no interface,
 * or one whose class does not read.
 */
static int
dev_iface(const char *dir, const char *port, const char *name, char *p,
    size_t len)
{
	size_t	n = strlen(port);
	char	c[4];

	if (strncmp(name, port, n) != 0 || name[n] != ':' ||
	    snprintf(p, len, "%s/%s", dir, name) >= (int)len ||
	    sys_line(p, "bInterfaceClass", c, sizeof(c)) != 0)
		return (-1);
	return (strcmp(c, DEV_CLASS_HID) == 0);
}

/*
 * The interfaces of the device at dir, at port, none authorized at its
 * coming (each root hub's interface_authorized_default is 0).  Those of
 * any class but HID's first: each authorized, then each probed (a CDC
 * driver claims the data interface beside its own, so none is probed
 * before all are authorized), then each looked at for a network link.
 * A network adapter (*net 1) keeps its HID interfaces out: one that
 * also types.  Any other device has them let in the same way.  One
 * whose class does not read stays out.  0, or -1 when a write failed.
 */
static int
dev_ifaces_let(const char *sysroot, const char *dir, const char *port,
    int *net)
{
	struct stat	 st;
	struct dirent	*e;
	DIR		*d;
	char		 p[PATH_MAX], f[PATH_MAX], probe[PATH_MAX];
	int		 hid, step, rv = 0;

	if (snprintf(probe, sizeof(probe), "%s/bus/usb/drivers_probe",
	    sysroot) >= (int)sizeof(probe) || (d = opendir(dir)) == NULL)
		return (-1);
	for (hid = 0; hid <= 1 && !*net && rv == 0; hid++)
		for (step = 0; step < 3 && rv == 0; step++) {
			rewinddir(d);
			while (rv == 0 && (e = readdir(d)) != NULL) {
				if (dev_iface(dir, port, e->d_name, p,
				    sizeof(p)) != hid)
					continue;
				if (step == 0)
					rv = snprintf(f, sizeof(f),
					    "%s/authorized", p) >=
					    (int)sizeof(f) ? -1 :
					    sys_put(f, "1");
				else if (step == 1)
					rv = sys_put(probe, e->d_name);
				else if (snprintf(f, sizeof(f), "%s/net", p) <
				    (int)sizeof(f) && stat(f, &st) == 0)
					*net = 1;
			}
		}
	(void)closedir(d);
	return (rv);
}

int
dev_agent_msg(const char *sysroot, const struct bus_msg *in,
    struct bus_msg *out, void (*say)(const char *))
{
	const struct bus_dev_auth	*a = &in->u.dev_auth;
	char				 dir[PATH_MAX], path[PATH_MAX];
	char				 line[128];
	unsigned long			 vid, pid;
	int				 net = 0, rv = 0;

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
	if (snprintf(dir, sizeof(dir), "%s/bus/usb/devices/%s", sysroot,
	    a->port) >= (int)sizeof(dir) || snprintf(path, sizeof(path),
	    "%s/authorized", dir) >= (int)sizeof(path) ||
	    sys_put(path, a->on ? "1" : "0") != 0)
		rv = -1;
	else if (a->on && (rv = dev_ifaces_let(sysroot, dir, a->port,
	    &net)) != 0 && sys_put(path, "0") != 0)
		return (-1);		/* in part, and not out again */
	if (rv != 0 || dev_agent_usb(sysroot, a->port, out) != 0) {
		(void)snprintf(line, sizeof(line), "dev: %s: authorized not "
		    "set to %d\n", a->port, (int)a->on);
		say(line);
		return (0);
	}
	(void)snprintf(line, sizeof(line), "dev: %s %04lx:%04lx %s\n", a->port,
	    vid, pid, !a->on ? "no longer authorized" : net ? "authorized, a "
	    "network adapter: its HID interfaces not" : "authorized");
	say(line);
	return (1);
}

int
dev_agent_input_node(const char *buf, size_t n, char *node, size_t len)
{
	const char	*action, *name, *path;

	if (strcmp(sys_uevent_field(buf, n, "SUBSYSTEM"), "input") != 0)
		return (0);
	name = sys_uevent_field(buf, n, "DEVNAME");
	path = sys_uevent_field(buf, n, "DEVPATH");
	/* A USB device's, under a root hub: never the VM's power button. */
	if (strncmp(name, DEV_EVENT, DEV_EVENT_LEN) != 0 ||
	    name[DEV_EVENT_LEN] == '\0' || strspn(name + DEV_EVENT_LEN,
	    "0123456789") != strlen(name + DEV_EVENT_LEN) ||
	    strlen(name + DEV_EVENT_LEN) > DEV_EVENT_DIGITS ||
	    strstr(path, "/usb") == NULL ||
	    snprintf(node, len, "/dev/%s", name) >= (int)len)
		return (0);
	action = sys_uevent_field(buf, n, "ACTION");
	return (strcmp(action, "add") == 0 ? 1 :
	    strcmp(action, "remove") == 0 ? 2 : 0);
}

int
dev_agent_link(const char *sysroot, const char *ifname)
{
	char		 p[PATH_MAX], l[PATH_MAX];
	const char	*base;
	ssize_t		 n;

	if (ifname[0] == '\0' || strchr(ifname, '/') != NULL ||
	    strcmp(ifname, ".") == 0 || strcmp(ifname, "..") == 0)
		return (DEV_LINK_NONE);
	/* Its device's driver: virtio-net's is the port. */
	if (snprintf(p, sizeof(p), "%s/class/net/%s/device/driver", sysroot,
	    ifname) < (int)sizeof(p) &&
	    (n = readlink(p, l, sizeof(l) - 1)) > 0) {
		l[n] = '\0';
		base = strrchr(l, '/');
		if (strcmp(base != NULL ? base + 1 : l, "virtio_net") == 0)
			return (DEV_LINK_PORT);
	}
	/* Its place: under a root hub is a USB device's. */
	if (snprintf(p, sizeof(p), "%s/class/net/%s", sysroot, ifname) >=
	    (int)sizeof(p) || (n = readlink(p, l, sizeof(l) - 1)) <= 0)
		return (DEV_LINK_NONE);
	l[n] = '\0';
	return (strstr(l, "/usb") != NULL ? DEV_LINK_USB : DEV_LINK_NONE);
}

void
dev_agent_input_init(struct bus_msg *out)
{
	memset(out, 0, sizeof(*out));
	out->hdr.type = BUS_MSG_DEV_INPUT;
	out->hdr.len = sizeof(out->u.dev_input);
}

int
dev_agent_input_add(struct bus_msg *out, uint16_t type, uint16_t code,
    int32_t value)
{
	struct bus_dev_input	*in = &out->u.dev_input;
	struct bus_dev_event	*e;

	/* A frame's end in it, but for one empty: nothing to end. */
	if (type == BUS_EV_SYN && (code != 0 || in->n == 0))
		return (0);
	if (!bus_msg_dev_event_ok(type, code, value))
		return (0);
	e = &in->ev[in->n++];
	e->type = type;
	e->code = code;
	e->value = value;
	return (type == BUS_EV_SYN || in->n == BUS_DEV_EVENTS);
}

void
dev_agent_link_rec(const char *sysroot, const char *ifname,
    const uint8_t mac[BUS_DEV_LINK_MAC], int carrier, struct bus_dev_link *out)
{
	static const uint8_t	 none[BUS_DEV_LINK_MAC];
	char			 dir[PATH_MAX], v[16], *end;
	long			 mbps;

	memset(out, 0, sizeof(*out));
	if (ifname == NULL)
		return;
	memcpy(out->mac, mac, sizeof(out->mac));
	/* No MAC: as no adapter, the record valid. */
	if (memcmp(mac, none, sizeof(none)) == 0)
		return;
	out->carrier = carrier != 0;
	if (snprintf(dir, sizeof(dir), "%s/class/net/%s", sysroot, ifname) >=
	    (int)sizeof(dir) || sys_line(dir, "speed", v, sizeof(v)) != 0)
		return;
	mbps = strtol(v, &end, 10);
	if (end != v && *end == '\0' && mbps > 0 && mbps <= BUS_DEV_LINK_MBPS)
		out->mbps = (uint32_t)mbps;
}
