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
 * test_dev_agent -- dev.vm's bus, both ends: its PID 1's
 * (lib/libsession/dev_agent.c) on a fake sysfs made here -- a device said,
 * its uevents, an AUTH carried out and the ones refused -- and the
 * compositor's table (bin/swm-wl/wl_devvm.c) taking what the agent says, and
 * refusing what a hostile dev.vm could.
 */

#include "bin/swm-wl/wl_devvm.h"
#include "lib/libsession/dev_agent.h"
#include "lib/libcompat/strl.h"
#include "regress/tally.h"

#include <sys/stat.h>

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char	root[200];
static char	said[256];

/* root/rel holding val and a newline.  0, or -1. */
static int
fake(const char *rel, const char *val)
{
	char	path[PATH_MAX], *p;
	FILE	*f;

	if (snprintf(path, sizeof(path), "%s/%s", root, rel) >=
	    (int)sizeof(path))
		return (-1);
	for (p = path + strlen(root) + 1; (p = strchr(p, '/')) != NULL; p++) {
		*p = '\0';
		if (mkdir(path, 0755) != 0 && errno != EEXIST)
			return (-1);
		*p = '/';
	}
	if ((f = fopen(path, "w")) == NULL)
		return (-1);
	(void)fprintf(f, "%s\n", val);
	return (fclose(f));
}

/* root/rel's first character into v[0], NUL when it does not read. */
static void
peek(const char *rel, char v[2])
{
	char	path[PATH_MAX];
	FILE	*f;
	int	c = EOF;

	(void)snprintf(path, sizeof(path), "%s/%s", root, rel);
	if ((f = fopen(path, "r")) != NULL) {
		c = fgetc(f);
		(void)fclose(f);
	}
	v[0] = c == EOF ? '\0' : (char)c;
	v[1] = '\0';
}

/* A USB device at port: its stamp's attributes and authorized. */
static int
fake_usb(const char *port, const char *vid, const char *pid,
    const char *product, const char *auth)
{
	static const char *const	 at[] = { "idVendor", "idProduct",
		"bcdDevice", "bDeviceClass", "bDeviceSubClass",
		"bDeviceProtocol", "manufacturer", "product", "authorized" };
	const char			*v[] = { vid, pid, "0111", "00", "00",
		"00", "QEMU", product, auth };
	char				 rel[PATH_MAX];
	size_t				 i;
	int				 rv = 0;

	for (i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
		(void)snprintf(rel, sizeof(rel), "bus/usb/devices/%s/%s", port,
		    at[i]);
		if (v[i] != NULL)
			rv |= fake(rel, v[i]);
	}
	return (rv);
}

static void
say(const char *line)
{
	(void)strlcpy(said, line, sizeof(said));
}

/* A kernel uevent's payload: its header, then each field, NUL each. */
static size_t
uevent(char *buf, size_t len, const char *action, const char *subsys,
    const char *type, const char *path)
{
	int	n;

	n = snprintf(buf, len, "%s@%s%cACTION=%s%cDEVPATH=%s%cSUBSYSTEM=%s%c"
	    "DEVTYPE=%s%c", action, path, 0, action, 0, path, 0, subsys, 0,
	    type, 0);
	return (n > 0 && (size_t)n < len ? (size_t)n : 0);
}

static void
test_agent(void)
{
	struct bus_msg	m, in;
	char		ev[512], v[2];
	size_t		n;
	int		ok;

	ok = dev_agent_usb(root, "1-1", &m) == 0 &&
	    m.hdr.type == BUS_MSG_DEV_USB &&
	    m.hdr.len == sizeof(m.u.dev_usb) &&
	    strcmp(m.u.dev_usb.port, "1-1") == 0 &&
	    strcmp(m.u.dev_usb.attr[BUS_DEV_VENDOR], "0627") == 0 &&
	    strcmp(m.u.dev_usb.attr[BUS_DEV_PRODUCT], "0001") == 0 &&
	    strcmp(m.u.dev_usb.attr[BUS_DEV_CLASS], "00") == 0 &&
	    strcmp(m.u.dev_usb.str[0], "") == 0 &&
	    strcmp(m.u.dev_usb.str[BUS_DEV_MAKER], "QEMU") == 0 &&
	    strcmp(m.u.dev_usb.str[BUS_DEV_NAME], "QEMU USB Keyboard") == 0 &&
	    m.u.dev_usb.authorized == 0 &&
	    bus_msg_validate_dev_usb(&m.u.dev_usb) == 0;
	tally_check(ok, "agent: a device said as its sysfs has it, no serial "
	    "an empty string");

	ok = dev_agent_usb(root, "usb1", &m) == -1 &&
	    dev_agent_usb(root, "../1-1", &m) == -1 &&
	    dev_agent_usb(root, "1-7", &m) == -1 &&
	    dev_agent_usb(root, "1-2", &m) == -1 &&
	    dev_agent_usb(root, "1-3", &m) == -1;
	tally_check(ok, "agent: no device said for a root hub, a path, one "
	    "not there, a vendor not hex, authorized neither 0 nor 1");

	n = uevent(ev, sizeof(ev), "add", "usb", "usb_device",
	    "/devices/pci0000:00/0000:00:01.0/usb1/1-1");
	ok = dev_agent_uevent(root, ev, n, &m) == 1 &&
	    m.hdr.type == BUS_MSG_DEV_USB &&
	    strcmp(m.u.dev_usb.port, "1-1") == 0;
	n = uevent(ev, sizeof(ev), "remove", "usb", "usb_device",
	    "/devices/pci0000:00/0000:00:01.0/usb1/1-4");
	ok = ok && dev_agent_uevent(root, ev, n, &m) == 1 &&
	    m.hdr.type == BUS_MSG_DEV_GONE &&
	    strcmp(m.u.dev_gone.port, "1-4") == 0 &&
	    bus_msg_validate_dev_gone(&m.u.dev_gone) == 0;
	n = uevent(ev, sizeof(ev), "add", "usb", "usb_interface",
	    "/devices/pci0000:00/0000:00:01.0/usb1/1-1/1-1:1.0");
	ok = ok && dev_agent_uevent(root, ev, n, &m) == 0;
	n = uevent(ev, sizeof(ev), "add", "usb", "usb_device",
	    "/devices/pci0000:00/0000:00:01.0/usb1");
	ok = ok && dev_agent_uevent(root, ev, n, &m) == 0;
	n = uevent(ev, sizeof(ev), "bind", "usb", "usb_device",
	    "/devices/pci0000:00/0000:00:01.0/usb1/1-1");
	ok = ok && dev_agent_uevent(root, ev, n, &m) == 0;
	n = uevent(ev, sizeof(ev), "add", "input", "usb_device",
	    "/devices/virtual/input/1-1");
	ok = ok && dev_agent_uevent(root, ev, n, &m) == 0;
	n = uevent(ev, sizeof(ev), "add", "usb", "usb_device",
	    "/devices/pci0000:00/0000:00:01.0/usb1/1-7");
	ok = ok && dev_agent_uevent(root, ev, n, &m) == 0;
	tally_check(ok, "agent: a device's add said, its remove said; an "
	    "interface, a root hub, a bind, another subsystem, one gone "
	    "already, not");

	memset(&in, 0, sizeof(in));
	in.hdr.type = BUS_MSG_DEV_AUTH;
	in.hdr.len = sizeof(in.u.dev_auth);
	(void)strlcpy(in.u.dev_auth.port, "1-1", sizeof(in.u.dev_auth.port));
	in.u.dev_auth.id = 0x06270001;
	in.u.dev_auth.on = 1;
	said[0] = '\0';
	ok = dev_agent_msg(root, &in, &m, say) == 1 &&
	    m.hdr.type == BUS_MSG_DEV_USB && m.u.dev_usb.authorized == 1 &&
	    strcmp(said, "dev: 1-1 0627:0001 authorized\n") == 0;
	peek("bus/usb/devices/1-1/authorized", v);
	ok = ok && v[0] == '1';
	peek("bus/usb/devices/1-1/1-1:1.0/authorized", v);
	ok = ok && v[0] == '1';
	tally_check(ok, "agent: an AUTH carried out, the device said again "
	    "authorized, its HID interface let in");

	in.u.dev_auth.id = 0x046dc52b;
	said[0] = '\0';
	ok = dev_agent_msg(root, &in, &m, say) == 0 &&
	    strstr(said, "not the device") != NULL;
	(void)strlcpy(in.u.dev_auth.port, "1-7", sizeof(in.u.dev_auth.port));
	in.u.dev_auth.id = 0x06270001;
	said[0] = '\0';
	ok = ok && dev_agent_msg(root, &in, &m, say) == 0 &&
	    strstr(said, "no such device") != NULL;
	(void)strlcpy(in.u.dev_auth.port, "../1", sizeof(in.u.dev_auth.port));
	ok = ok && dev_agent_msg(root, &in, &m, say) == -1;
	(void)strlcpy(in.u.dev_auth.port, "1-1", sizeof(in.u.dev_auth.port));
	in.u.dev_auth.on = 2;
	ok = ok && dev_agent_msg(root, &in, &m, say) == -1;
	in.u.dev_auth.on = 0;
	in.hdr.type = BUS_MSG_DEV_GONE;
	ok = ok && dev_agent_msg(root, &in, &m, say) == -1;
	tally_check(ok, "agent: an AUTH of another id, of no device, refused "
	    "and said; one naming a path, one not valid, any other message "
	    "ends the bus");
}

/* An AUTH on of the device at port, id. */
static int
auth(const char *port, uint32_t id, struct bus_msg *m)
{
	struct bus_msg	in;

	memset(&in, 0, sizeof(in));
	in.hdr.type = BUS_MSG_DEV_AUTH;
	in.hdr.len = sizeof(in.u.dev_auth);
	(void)strlcpy(in.u.dev_auth.port, port, sizeof(in.u.dev_auth.port));
	in.u.dev_auth.id = id;
	in.u.dev_auth.on = 1;
	said[0] = '\0';
	return (dev_agent_msg(root, &in, m, say));
}

static void
test_ifaces(void)
{
	struct bus_msg	m;
	char		v[2];
	int		ok;

	/* CDC's two interfaces, a HID one, one whose class does not read. */
	ok = fake("bus/usb/drivers_probe", "") == 0 &&
	    auth("1-5", 0x0525a4a2, &m) == 1 && m.u.dev_usb.authorized == 1 &&
	    strcmp(said, "dev: 1-5 0525:a4a2 authorized, a network adapter: "
	    "its HID interfaces not\n") == 0;
	peek("bus/usb/devices/1-5/1-5:1.0/authorized", v);
	ok = ok && v[0] == '1';
	peek("bus/usb/devices/1-5/1-5:1.1/authorized", v);
	ok = ok && v[0] == '1';
	peek("bus/usb/devices/1-5/1-5:1.2/authorized", v);
	ok = ok && v[0] == '0';
	peek("bus/usb/devices/1-5/1-5:1.3/authorized", v);
	ok = ok && v[0] == '0';
	peek("bus/usb/drivers_probe", v);
	ok = ok && v[0] == '1';
	tally_check(ok, "ifaces: a network adapter's CDC interfaces let in "
	    "and probed, its HID one and one of no class out");

	ok = auth("1-6", 0x0525a4a2, &m) == 0 &&
	    strcmp(said, "dev: 1-6: authorized not set to 1\n") == 0;
	peek("bus/usb/devices/1-6/authorized", v);
	ok = ok && v[0] == '0';
	tally_check(ok, "ifaces: an interface's write that fails puts the "
	    "device out whole, said");
}

static void
test_table(void)
{
	static struct devvm_usbs	t;
	struct bus_msg			m, g, a;
	struct bus_dev_usb		one;
	char				line[96], port[16];
	int				i, ok;

	(void)dev_agent_usb(root, "1-4", &m);
	ok = devvm_take(&t, &m, line, sizeof(line)) == 2 && t.n == 1 &&
	    strcmp(line, "usb 1-4 0627:0001 class 00, not authorized") == 0;
	ok = ok && devvm_take(&t, &m, line, sizeof(line)) == 1 && t.n == 1;
	m.u.dev_usb.authorized = 1;
	ok = ok && devvm_take(&t, &m, line, sizeof(line)) == 1 && t.n == 1 &&
	    t.d[0].authorized == 1 && devvm_let_in(&t, NULL) == 1 &&
	    strstr(line, ", authorized") != NULL;
	devvm_auth(&t.d[0], 0, &a);
	ok = ok && a.hdr.type == BUS_MSG_DEV_AUTH &&
	    a.hdr.len == sizeof(a.u.dev_auth) &&
	    strcmp(a.u.dev_auth.port, "1-4") == 0 &&
	    a.u.dev_auth.id == 0x06270001 && a.u.dev_auth.on == 0 &&
	    bus_msg_validate_dev_auth(&a.u.dev_auth) == 0;
	memset(&g, 0, sizeof(g));
	g.hdr.type = BUS_MSG_DEV_GONE;
	(void)strlcpy(g.u.dev_gone.port, "1-4", sizeof(g.u.dev_gone.port));
	ok = ok && devvm_take(&t, &g, line, sizeof(line)) == 1 && t.n == 0 &&
	    strcmp(line, "usb 1-4 0627:0001 removed") == 0;
	ok = ok && devvm_take(&t, &g, line, sizeof(line)) == 0 && line[0] == 0;
	ok = ok && devvm_let_in(&t, NULL) == 0;
	ok = ok && devvm_same(&t, &m.u.dev_usb) == NULL;
	(void)devvm_take(&t, &m, line, sizeof(line));
	ok = ok && devvm_same(&t, &m.u.dev_usb) == &t.d[0];
	(void)strlcpy(m.u.dev_usb.attr[BUS_DEV_PRODUCT], "0002",
	    sizeof(m.u.dev_usb.attr[0]));
	ok = ok && devvm_same(&t, &m.u.dev_usb) == NULL;
	(void)strlcpy(m.u.dev_usb.attr[BUS_DEV_PRODUCT], "0001",
	    sizeof(m.u.dev_usb.attr[0]));
	(void)strlcpy(m.u.dev_usb.str[0], "S2", sizeof(m.u.dev_usb.str[0]));
	ok = ok && devvm_same(&t, &m.u.dev_usb) == NULL;
	m.u.dev_usb.str[0][0] = m.u.dev_usb.str[0][1] = '\0';
	m.u.dev_usb.authorized = !m.u.dev_usb.authorized;
	ok = ok && devvm_same(&t, &m.u.dev_usb) == &t.d[0];
	m.u.dev_usb.authorized = !m.u.dev_usb.authorized;
	(void)devvm_take(&t, &g, line, sizeof(line));
	tally_check(ok, "table: a device added, said again as its state, its "
	    "AUTH made, removed; a removal of none no change; found only while "
	    "every field of its stamp is the same");

	for (i = 0; i < DEVVM_USBS + 1; i++) {
		(void)snprintf(port, sizeof(port), "2-%d", i + 1);
		(void)strlcpy(m.u.dev_usb.port, port, sizeof(m.u.dev_usb.port));
		ok = devvm_take(&t, &m, line, sizeof(line)) ==
		    (i < DEVVM_USBS ? 2 : 0) && ok;
	}
	ok = ok && t.n == DEVVM_USBS && strstr(line, "refused") != NULL;
	tally_check(ok, "table: %d devices held, one more refused and said",
	    DEVVM_USBS);

	ok = devvm_let_in(&t, &one) == DEVVM_USBS && one.port[0] == '\0';
	t.n = 2;
	t.d[1].authorized = 0;
	ok = ok && devvm_let_in(&t, &one) == 1 &&
	    strcmp(one.port, "2-1") == 0 && one.authorized == 1;
	t.d[0].authorized = 0;
	ok = ok && devvm_let_in(&t, &one) == 0 && one.port[0] == '\0';
	devvm_grant(&t, &t.d[0], true);
	ok = ok && devvm_let_in(&t, &one) == 1 && strcmp(one.port, "2-1") == 0;
	m.u.dev_usb = t.d[0];
	m.u.dev_usb.authorized = 1;
	ok = ok && devvm_take(&t, &m, line, sizeof(line)) == 1 && t.granted[0];
	(void)strlcpy(m.u.dev_usb.attr[BUS_DEV_PRODUCT], "0002",
	    sizeof(m.u.dev_usb.attr[0]));
	m.u.dev_usb.authorized = 0;
	ok = ok && devvm_take(&t, &m, line, sizeof(line)) == 2 &&
	    !t.granted[0] && devvm_let_in(&t, NULL) == 0;
	devvm_grant(&t, &t.d[0], true);
	devvm_grant(&t, &t.d[0], false);
	ok = ok && devvm_let_in(&t, NULL) == 0;
	tally_check(ok, "table: the devices let in counted, the dom0's grants "
	    "whatever dev.vm says, kept while its stamp is, not for another "
	    "device at its port; the one given when it is the one, none else");

	t.n = 0;
	(void)strlcpy(m.u.dev_usb.port, "usb1", sizeof(m.u.dev_usb.port));
	ok = devvm_take(&t, &m, line, sizeof(line)) == -1;
	(void)strlcpy(m.u.dev_usb.port, "1-4", sizeof(m.u.dev_usb.port));
	(void)strlcpy(m.u.dev_usb.attr[0], "06Z7", sizeof(m.u.dev_usb.attr[0]));
	ok = ok && devvm_take(&t, &m, line, sizeof(line)) == -1;
	(void)strlcpy(m.u.dev_usb.attr[0], "0627", sizeof(m.u.dev_usb.attr[0]));
	m.u.dev_usb.str[BUS_DEV_NAME][BUS_DEV_STR - 1] = 'x';
	ok = ok && devvm_take(&t, &m, line, sizeof(line)) == -1;
	m.u.dev_usb.str[BUS_DEV_NAME][BUS_DEV_STR - 1] = '\0';
	m.u.dev_usb.authorized = 2;
	ok = ok && devvm_take(&t, &m, line, sizeof(line)) == -1;
	(void)strlcpy(g.u.dev_gone.port, "1-4:1.0", sizeof(g.u.dev_gone.port));
	ok = ok && devvm_take(&t, &g, line, sizeof(line)) == -1;
	a.hdr.type = BUS_MSG_DEV_AUTH;
	ok = ok && devvm_take(&t, &a, line, sizeof(line)) == -1 && t.n == 0;
	tally_check(ok, "table: a root hub, a vendor not hex, a string not "
	    "ended, authorized 2, an interface's GONE, an AUTH from dev.vm: "
	    "each ends the bus, nothing taken");
}

/* An input uevent's payload: its header, then each field, NUL each. */
static size_t
input_uevent(char *buf, size_t len, const char *action, const char *name,
    const char *path)
{
	int	n;

	n = snprintf(buf, len, "%s@%s%cACTION=%s%cDEVPATH=%s%cSUBSYSTEM=input"
	    "%cDEVNAME=%s%c", action, path, 0, action, 0, path, 0, 0, name, 0);
	return (n > 0 && (size_t)n < len ? (size_t)n : 0);
}

static void
test_input(void)
{
	struct bus_msg	m;
	char		ev[512], node[32];
	size_t		n;
	int		i, ok;

	n = input_uevent(ev, sizeof(ev), "add", "input/event3",
	    "/devices/pci0000:00/0000:00:1d.0/usb1/1-1/1-1:1.0/0003:0627:0001"
	    ".0001/input/input5/event3");
	ok = dev_agent_input_node(ev, n, node, sizeof(node)) == 1 &&
	    strcmp(node, "/dev/input/event3") == 0;
	n = input_uevent(ev, sizeof(ev), "remove", "input/event3",
	    "/devices/pci0000:00/0000:00:1d.0/usb1/1-1/1-1:1.0/0003:0627:0001"
	    ".0001/input/input5/event3");
	ok = ok && dev_agent_input_node(ev, n, node, sizeof(node)) == 2;
	n = input_uevent(ev, sizeof(ev), "add", "input/event0",
	    "/devices/LNXSYSTM:00/LNXPWRBN:00/input/input0/event0");
	ok = ok && dev_agent_input_node(ev, n, node, sizeof(node)) == 0;
	n = input_uevent(ev, sizeof(ev), "add", "input/mouse0",
	    "/devices/pci0000:00/0000:00:1d.0/usb1/1-1/input/input5/mouse0");
	ok = ok && dev_agent_input_node(ev, n, node, sizeof(node)) == 0;
	n = input_uevent(ev, sizeof(ev), "add", "input/event../x",
	    "/devices/pci0000:00/0000:00:1d.0/usb1/1-1/input/input5/x");
	ok = ok && dev_agent_input_node(ev, n, node, sizeof(node)) == 0;
	tally_check(ok, "agent: a USB input's event node, its add and remove; "
	    "the VM's power button, a mouse node, a name with a path, not");

	dev_agent_input_init(&m);
	ok = dev_agent_input_add(&m, BUS_EV_SYN, 0, 0) == 0 &&
	    dev_agent_input_add(&m, BUS_EV_KEY, 30, 2) == 0 &&
	    dev_agent_input_add(&m, 4, 4, 30) == 0 &&
	    dev_agent_input_add(&m, BUS_EV_REL, 11, 120) == 0 &&
	    dev_agent_input_add(&m, BUS_EV_REL, BUS_REL_X, BUS_DEV_REL_MAX + 1)
	    == 0 &&
	    m.u.dev_input.n == 0;
	ok = ok && dev_agent_input_add(&m, BUS_EV_KEY, 30, 1) == 0 &&
	    dev_agent_input_add(&m, BUS_EV_REL, BUS_REL_X, 3) == 0 &&
	    dev_agent_input_add(&m, BUS_EV_SYN, 0, 0) == 1 &&
	    m.u.dev_input.n == 3 && m.hdr.type == BUS_MSG_DEV_INPUT &&
	    bus_msg_validate_dev_input(&m.u.dev_input) == 0;
	dev_agent_input_init(&m);
	for (i = 0; i < BUS_DEV_EVENTS - 1; i++)
		ok = dev_agent_input_add(&m, BUS_EV_REL, BUS_REL_Y, 1) == 0 &&
		    ok;
	ok = ok && dev_agent_input_add(&m, BUS_EV_REL, BUS_REL_Y, 1) == 1 &&
	    bus_msg_validate_dev_input(&m.u.dev_input) == 0;
	tally_check(ok, "agent: an empty frame not sent; a repeat, another "
	    "type, a hi-res wheel, a motion past its bound dropped; a frame sent at its end, a full "
	    "one at once");
}

/* What the translator gave, in order, as text. */
static char	got[256];

static void
got_key(void *arg, uint32_t code, bool down)
{
	(void)arg;
	(void)snprintf(got + strlen(got), sizeof(got) - strlen(got),
	    "k%u%c ", code, down ? '+' : '-');
}

static void
got_button(void *arg, uint32_t code, bool down)
{
	(void)arg;
	(void)snprintf(got + strlen(got), sizeof(got) - strlen(got),
	    "b%x%c ", code, down ? '+' : '-');
}

static void
got_motion(void *arg, int32_t dx, int32_t dy)
{
	(void)arg;
	(void)snprintf(got + strlen(got), sizeof(got) - strlen(got),
	    "m%d,%d ", dx, dy);
}

static void
got_axis(void *arg, bool h, int32_t v)
{
	(void)arg;
	(void)snprintf(got + strlen(got), sizeof(got) - strlen(got),
	    "%c%d ", h ? 'h' : 'v', v);
}

static void
got_frame(void *arg)
{
	(void)arg;
	(void)strlcat(got, "| ", sizeof(got));
}

static void
test_translate(void)
{
	static const struct devvm_input_ops	ops = { got_key, got_button,
		got_motion, got_axis, got_frame };
	struct devvm_motion	mo = { 0, 0 };
	struct bus_msg		m;
	int			i, ok;

	dev_agent_input_init(&m);
	(void)dev_agent_input_add(&m, BUS_EV_KEY, 30, 1);
	(void)dev_agent_input_add(&m, BUS_EV_KEY, 0x110, 1);
	(void)dev_agent_input_add(&m, BUS_EV_KEY, 0x120, 1);
	(void)dev_agent_input_add(&m, BUS_EV_KEY, 0x161, 0);
	(void)dev_agent_input_add(&m, BUS_EV_REL, BUS_REL_X, 3);
	(void)dev_agent_input_add(&m, BUS_EV_REL, BUS_REL_X, 2);
	(void)dev_agent_input_add(&m, BUS_EV_REL, BUS_REL_WHEEL, -1);
	(void)dev_agent_input_add(&m, BUS_EV_SYN, 0, 0);
	m.u.dev_input.ev[m.u.dev_input.n++] =
	    (struct bus_dev_event){ BUS_EV_REL, BUS_REL_Y, 4 };
	got[0] = '\0';
	ok = devvm_input(&m, &mo, &ops, NULL) == 0 &&
	    strcmp(got, "k30+ b110+ k353- v-1 m5,0 | ") == 0 &&
	    mo.dx == 0 && mo.dy == 4;
	dev_agent_input_init(&m);
	(void)dev_agent_input_add(&m, BUS_EV_REL, BUS_REL_HWHEEL, 2);
	(void)dev_agent_input_add(&m, BUS_EV_SYN, 0, 0);
	got[0] = '\0';
	ok = ok && devvm_input(&m, &mo, &ops, NULL) == 0 &&
	    strcmp(got, "h2 m0,4 | ") == 0;
	dev_agent_input_init(&m);
	m.u.dev_input.n = 3;
	for (i = 0; i < 3; i++)
		m.u.dev_input.ev[i] = (struct bus_dev_event){ BUS_EV_REL,
		    BUS_REL_X, BUS_DEV_REL_MAX };
	got[0] = '\0';
	ok = ok && devvm_input(&m, &mo, &ops, NULL) == 0 &&
	    mo.dx == DEVVM_MOTION_MAX && got[0] == '\0';
	m.u.dev_input.ev[0].type = 9;
	ok = ok && devvm_input(&m, &mo, &ops, NULL) == -1;
	m.hdr.type = BUS_MSG_DEV_USB;
	ok = ok && devvm_input(&m, &mo, &ops, NULL) == -1;
	if (!ok)
		tally_detail("got \"%s\", dx %d dy %d", got, mo.dx, mo.dy);
	tally_check(ok, "table: input as keys and mouse buttons (others "
	    "dropped), motion summed to the frame's end and carried, wheels, "
	    "a sum held; a message not valid or not INPUT ends the bus");
}

/* root/rel a symlink to to. */
static int
fake_link(const char *rel, const char *to)
{
	char	path[PATH_MAX];

	if (snprintf(path, sizeof(path), "%s/%s", root, rel) >=
	    (int)sizeof(path))
		return (-1);
	return (symlink(to, path));
}

/*
 * A network link as sysfs has it: class/net/name to its directory under
 * its device dev, whose device link goes back to dev, and dev's driver
 * drv ("" none).
 */
static int
fake_net(const char *name, const char *dev, const char *drv)
{
	char	rel[PATH_MAX], to[PATH_MAX];

	(void)snprintf(rel, sizeof(rel), "devices/%s/net/%s/ifindex", dev,
	    name);
	if (fake(rel, "1") != 0 || fake("class/net/keep", "") != 0)
		return (-1);
	(void)snprintf(rel, sizeof(rel), "devices/%s/net/%s/device", dev,
	    name);
	if (fake_link(rel, "../..") != 0)
		return (-1);
	(void)snprintf(rel, sizeof(rel), "class/net/%s", name);
	(void)snprintf(to, sizeof(to), "../../devices/%s/net/%s", dev, name);
	if (fake_link(rel, to) != 0)
		return (-1);
	if (drv[0] == '\0')
		return (0);
	(void)snprintf(rel, sizeof(rel), "devices/%s/driver", dev);
	(void)snprintf(to, sizeof(to), "../../bus/x/drivers/%s", drv);
	return (fake_link(rel, to));
}

static void
test_link(void)
{
	static const uint8_t	mac[] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
	static const uint8_t	none[BUS_DEV_LINK_MAC];
	struct bus_dev_link	l;
	int			ok;

	if (fake_net("eth0", "pci0/virtio0", "virtio_net") != 0 ||
	    fake_net("eth1", "pci0/usb2/2-1/2-1:1.0", "r8152") != 0 ||
	    fake_net("lo", "virtual", "") != 0 ||
	    fake_net("eth2", "pci0/0000:00:05.0", "e1000e") != 0) {
		tally_check(0, "link: the fake sysfs");
		return;
	}
	ok = dev_agent_link(root, "eth0") == DEV_LINK_PORT &&
	    dev_agent_link(root, "eth1") == DEV_LINK_USB &&
	    dev_agent_link(root, "lo") == DEV_LINK_NONE &&
	    dev_agent_link(root, "eth2") == DEV_LINK_NONE &&
	    dev_agent_link(root, "eth9") == DEV_LINK_NONE &&
	    dev_agent_link(root, "") == DEV_LINK_NONE &&
	    dev_agent_link(root, "..") == DEV_LINK_NONE &&
	    dev_agent_link(root, "../net/eth1") == DEV_LINK_NONE;
	tally_check(ok, "link: virtio-net's driver is the port, a link under "
	    "a root hub an adapter; any other link, a missing one, or a name "
	    "with a path is neither");

	ok = fake("devices/pci0/usb2/2-1/2-1:1.0/net/eth1/speed", "1000\n") ==
	    0;
	dev_agent_link_rec(root, "eth1", mac, 1, &l);
	ok = ok && memcmp(l.mac, mac, sizeof(mac)) == 0 && l.carrier == 1 &&
	    l.mbps == 1000 && bus_msg_validate_dev_link(&l) == 0;
	ok = ok && fake("devices/pci0/usb2/2-1/2-1:1.0/net/eth1/speed",
	    "-1\n") == 0;
	dev_agent_link_rec(root, "eth1", mac, 0, &l);
	ok = ok && l.carrier == 0 && l.mbps == 0 &&
	    bus_msg_validate_dev_link(&l) == 0;
	dev_agent_link_rec(root, "eth1", none, 1, &l);
	ok = ok && memcmp(l.mac, none, sizeof(none)) == 0 && l.carrier == 0 &&
	    bus_msg_validate_dev_link(&l) == 0;
	dev_agent_link_rec(root, NULL, mac, 1, &l);
	ok = ok && l.carrier == 0 && l.mac[0] == 0 &&
	    bus_msg_validate_dev_link(&l) == 0;
	tally_check(ok, "link: the adapter's record: its MAC, carrier and "
	    "speed; an unknown speed 0; no MAC or no adapter, all zeros");
}

int
main(void)
{
	const char	*tmp = getenv("TMPDIR");
	char		 rm[sizeof(root) + 16];

	tally_plan(16);
	(void)snprintf(root, sizeof(root), "%s/test_dev_agent.XXXXXX",
	    tmp != NULL && tmp[0] != '\0' ? tmp : "/var/tmp");
	if (mkdtemp(root) == NULL) {
		perror("mkdtemp");
		return (1);
	}
	if (fake_usb("1-1", "0627", "0001", "QEMU USB Keyboard", "0") != 0 ||
	    fake_usb("1-2", "06zz", "0001", "bad", "0") != 0 ||
	    fake_usb("1-3", "0627", "0001", "bad", "2") != 0 ||
	    fake_usb("1-4", "0627", "0001", "QEMU USB Keyboard", "0") != 0 ||
	    fake("bus/usb/devices/1-1/1-1:1.0/bInterfaceClass", "03") != 0 ||
	    fake("bus/usb/devices/1-1/1-1:1.0/authorized", "0") != 0 ||
	    fake_usb("1-5", "0525", "a4a2", "RNDIS/Ethernet Gadget", "0") != 0 ||
	    fake("bus/usb/devices/1-5/1-5:1.0/bInterfaceClass", "02") != 0 ||
	    fake("bus/usb/devices/1-5/1-5:1.0/authorized", "0") != 0 ||
	    fake("bus/usb/devices/1-5/1-5:1.0/net/usb0/address", "") != 0 ||
	    fake("bus/usb/devices/1-5/1-5:1.1/bInterfaceClass", "0a") != 0 ||
	    fake("bus/usb/devices/1-5/1-5:1.1/authorized", "0") != 0 ||
	    fake("bus/usb/devices/1-5/1-5:1.2/bInterfaceClass", "03") != 0 ||
	    fake("bus/usb/devices/1-5/1-5:1.2/authorized", "0") != 0 ||
	    fake("bus/usb/devices/1-5/1-5:1.3/authorized", "0") != 0 ||
	    fake_usb("1-6", "0525", "a4a2", "RNDIS/Ethernet Gadget", "0") != 0 ||
	    fake("bus/usb/devices/1-6/1-6:1.0/bInterfaceClass", "02") != 0 ||
	    fake("bus/usb/devices/1-6/1-6:1.0/authorized/x", "") != 0 ||
	    fake("bus/usb/drivers_probe", "") != 0) {
		perror("fake sysfs");
		return (1);
	}
	test_agent();
	test_ifaces();
	test_table();
	test_input();
	test_translate();
	test_link();
	(void)snprintf(rm, sizeof(rm), "rm -rf -- '%s'", root);
	if (system(rm) != 0)
		tally_detail("%s left", root);
	return (tally_done());
}
