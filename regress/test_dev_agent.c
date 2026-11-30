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
	char		ev[512], path[PATH_MAX], v[8];
	size_t		n;
	FILE		*f;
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
	    strstr(said, "1-1 0627:0001 authorized") != NULL;
	(void)snprintf(path, sizeof(path), "%s/bus/usb/devices/1-1/authorized",
	    root);
	v[0] = '\0';
	if ((f = fopen(path, "r")) != NULL) {
		if (fgets(v, sizeof(v), f) == NULL)
			v[0] = '\0';
		(void)fclose(f);
	}
	ok = ok && v[0] == '1';
	tally_check(ok, "agent: an AUTH carried out, the device said again "
	    "authorized");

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

static void
test_table(void)
{
	static struct devvm_usbs	t;
	struct bus_msg			m, g, a;
	char				line[96], port[16];
	int				i, ok;

	(void)dev_agent_usb(root, "1-4", &m);
	ok = devvm_take(&t, &m, line, sizeof(line)) == 2 && t.n == 1 &&
	    strcmp(line, "usb 1-4 0627:0001 class 00, not authorized") == 0;
	ok = ok && devvm_take(&t, &m, line, sizeof(line)) == 1 && t.n == 1;
	m.u.dev_usb.authorized = 1;
	ok = ok && devvm_take(&t, &m, line, sizeof(line)) == 1 && t.n == 1 &&
	    t.d[0].authorized == 1 && strstr(line, ", authorized") != NULL;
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

int
main(void)
{
	const char	*tmp = getenv("TMPDIR");
	char		 rm[sizeof(root) + 16];

	tally_plan(8);
	(void)snprintf(root, sizeof(root), "%s/test_dev_agent.XXXXXX",
	    tmp != NULL && tmp[0] != '\0' ? tmp : "/var/tmp");
	if (mkdtemp(root) == NULL) {
		perror("mkdtemp");
		return (1);
	}
	if (fake_usb("1-1", "0627", "0001", "QEMU USB Keyboard", "0") != 0 ||
	    fake_usb("1-2", "06zz", "0001", "bad", "0") != 0 ||
	    fake_usb("1-3", "0627", "0001", "bad", "2") != 0 ||
	    fake_usb("1-4", "0627", "0001", "QEMU USB Keyboard", "0") != 0) {
		perror("fake sysfs");
		return (1);
	}
	test_agent();
	test_table();
	(void)snprintf(rm, sizeof(rm), "rm -rf -- '%s'", root);
	if (system(rm) != 0)
		tally_detail("%s left", root);
	return (tally_done());
}
