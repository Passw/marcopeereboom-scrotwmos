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
 * test_f7_detail -- F7's USB device detail (bin/swm-wl/wl_f7.c) on a
 * fake sysfs made here:
 *
 *   hid      a receiver: port, id, firmware, strings, speed, class by
 *            interface, each interface its class, driver and event node
 *            (compositor's, or refused), power from the descriptors,
 *            used by dom0, remembered, plugged in
 *   storage  a SuperSpeed stick: 8 mA units, sda not its partition,
 *            no serial
 *   blocked  unauthorized: interfaces from the descriptors (alternate 0
 *            alone), no driver, used by none; removed when F7 put it out
 *   probing  authorized, no driver yet: strings not read, nor its stamp
 *   many     interfaces past F7_DIFS counted; a long product cut
 *   ports    a port only: an interface, a root hub, "..", "" refused;
 *            one gone says so
 *   words    labels only, every line within F7's width, no line 0
 *   popups   d's on the stick: its disk stopped, a CAUTION; a's on the
 *            blocked one: its classes, a keyboard's CAUTION; one gone
 *   inputs   an event node's USB port through sysfs; not on USB, "-"
 */

#include "bin/swm-wl/wl_f7.h"
#include "regress/tally.h"

#include <sys/stat.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WIDTH	106	/* PANEL_COLS less the frame */
#define RAW	256

static char	root[200];

/* root/rel holding val and a newline; NULL: a directory.  0, or -1. */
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
	if (val == NULL)
		return (mkdir(path, 0755) != 0 && errno != EEXIST ? -1 : 0);
	if ((f = fopen(path, "w")) == NULL)
		return (-1);
	(void)fprintf(f, "%s\n", val);
	return (fclose(f));
}

/* root/rel a link to to, as sysfs's driver link. */
static int
fake_link(const char *rel, const char *to)
{
	char	path[PATH_MAX];

	if (snprintf(path, sizeof(path), "%s/%s", root, rel) >=
	    (int)sizeof(path))
		return (-1);
	return (symlink(to, path));
}

/* root/rel holding n raw bytes. */
static int
fake_raw(const char *rel, const unsigned char *b, size_t n)
{
	char	path[PATH_MAX];
	FILE	*f;

	if (snprintf(path, sizeof(path), "%s/%s", root, rel) >=
	    (int)sizeof(path) || (f = fopen(path, "w")) == NULL)
		return (-1);
	if (fwrite(b, 1, n, f) != n) {
		(void)fclose(f);
		return (-1);
	}
	return (fclose(f));
}

/*
 * A device at port: its plain files, each pair a name and its value,
 * under bus/usb/devices/port.
 */
static int
fake_dev(const char *port, const char *const *kv, size_t n)
{
	char	rel[PATH_MAX];
	size_t	i;
	int	rv = 0;

	for (i = 0; i + 1 < n; i += 2) {
		(void)snprintf(rel, sizeof(rel), "bus/usb/devices/%s/%s", port,
		    kv[i]);
		rv |= fake(rel, kv[i + 1]);
	}
	return (rv);
}

/* A device descriptor, then a configuration: bMaxPower mp, attrs at. */
static size_t
desc_head(unsigned char *b, unsigned char mp, unsigned char at)
{
	memset(b, 0, 27);
	b[0] = 18;
	b[1] = 0x01;
	b[18] = 9;
	b[19] = 0x02;
	b[25] = at;
	b[26] = mp;
	return (27);
}

/* An interface descriptor: its number, alternate setting and class. */
static size_t
desc_if(unsigned char *b, unsigned char num, unsigned char alt,
    unsigned char cls)
{
	memset(b, 0, 9);
	b[0] = 9;
	b[1] = 0x04;
	b[2] = num;
	b[3] = alt;
	b[5] = cls;
	return (9);
}

/* s is labels: no "the" or "a", no parenthesis, no sentence. */
static bool
label_ok(const char *s)
{
	size_t	n = strlen(s);

	if (strstr(s, " the ") != NULL || strncmp(s, "the ", 4) == 0 ||
	    strstr(s, " a ") != NULL || strncmp(s, "a ", 2) == 0 ||
	    strchr(s, '(') != NULL || strchr(s, ')') != NULL ||
	    strstr(s, ". ") != NULL || (n > 0 && s[n - 1] == '.') ||
	    n > WIDTH) {
		tally_detail("not labels or too wide: \"%s\"", s);
		return (false);
	}
	return (true);
}

/* d's line labelled label is want; said if not. */
static bool
has(const struct f7_detail *d, const char *label, const char *want)
{
	char	line[F7_DCOLS];
	int	i;

	(void)panel_status(line, sizeof(line), label, want);
	for (i = 0; i < d->n; i++)
		if (strcmp(d->l[i], line) == 0)
			return (true);
	tally_detail("no line \"%s\"", line);
	for (i = 0; i < d->n; i++)
		tally_detail("  have \"%s\"", d->l[i]);
	return (false);
}

/* No line of d labelled label. */
static bool
lacks(const struct f7_detail *d, const char *label)
{
	char	pre[F7_DCOLS];
	int	i;

	(void)panel_status(pre, sizeof(pre), label, "");
	for (i = 0; i < d->n; i++)
		if (strncmp(d->l[i], pre, strlen(pre)) == 0) {
			tally_detail("line \"%s\"", d->l[i]);
			return (false);
		}
	return (true);
}

static const struct f7_take	takes[] = {
	{ "event5", false, false },
	{ "event6", true, false },
	{ "event9", false, true },
};

static void
fake_box(void)
{
	static const char *const	hid[] = {
		"authorized", "1", "busnum", "1", "devnum", "5",
		"idVendor", "046d", "idProduct", "c52b", "bcdDevice", "1210",
		"manufacturer", "Logitech", "product", "USB Receiver",
		"speed", "12", "version", " 2.00", "bDeviceClass", "00",
		"power/control", "auto", "power/autosuspend_delay_ms", "2000",
		"power/runtime_status", "active",
		"power/connected_duration", "754000",
		"1-2:1.0/bInterfaceClass", "03", "1-2:1.1/bInterfaceClass",
		"03", "1-2:1.0/0003:046D:C52B.0001/input/input5/name", "x",
		"1-2:1.1/0003:046D:C52B.0002/input/input6/name", "x" };
	static const char *const	stick[] = {
		"authorized", "1", "busnum", "2", "devnum", "2",
		"idVendor", "0781", "idProduct", "5583", "bcdDevice", "0100",
		"manufacturer", "SanDisk", "product", "Ultra Fit",
		"speed", "5000", "version", " 3.20", "bDeviceClass", "00",
		"power/control", "on", "power/runtime_status", "active",
		"power/connected_duration", "3723000",
		"2-1:1.0/bInterfaceClass", "08" };
	static const char *const	wait[] = {
		"authorized", "0", "busnum", "1", "devnum", "7",
		"idVendor", "1234", "idProduct", "5678", "bcdDevice", "0001",
		"product", "Disk", "speed", "480", "version", " 2.00",
		"bDeviceClass", "00" };
	static const char *const	probe[] = {
		"authorized", "1", "busnum", "1", "devnum", "6",
		"idVendor", "abcd", "idProduct", "0001", "bcdDevice", "0100",
		"product", "Slow", "serial", "S1", "speed", "480",
		"version", " 2.00", "bDeviceClass", "03",
		"1-3:1.0/bInterfaceClass", "03" };
	static const char *const	dock[] = {
		"authorized", "1", "busnum", "3", "devnum", "2",
		"idVendor", "0bda", "idProduct", "8153", "bcdDevice", "3000",
		"product", "Dock with a very long product name that goes on and"
		" on past any room", "speed", "480", "version", " 2.10",
		"bDeviceClass", "ef" };
	unsigned char	b[128];
	char		rel[PATH_MAX];
	size_t		n;
	int		i, rv = 0;

	rv |= fake_dev("1-2", hid, sizeof(hid) / sizeof(hid[0]));
	rv |= fake("bus/usb/devices/1-2/1-2:1.0/0003:046D:C52B.0001/input/"
	    "input5/event5", NULL);
	rv |= fake("bus/usb/devices/1-2/1-2:1.1/0003:046D:C52B.0002/input/"
	    "input6/event6", NULL);
	rv |= fake_link("bus/usb/devices/1-2/driver",
	    "../../../bus/usb/drivers/usb");
	rv |= fake_link("bus/usb/devices/1-2/1-2:1.0/driver",
	    "../../../../bus/usb/drivers/usbhid");
	rv |= fake_link("bus/usb/devices/1-2/1-2:1.1/driver",
	    "../../../../bus/usb/drivers/usbhid");
	n = desc_head(b, 49, 0xa0);
	n += desc_if(b + n, 0, 0, 0x03);
	n += desc_if(b + n, 1, 0, 0x03);
	rv |= fake_raw("bus/usb/devices/1-2/descriptors", b, n);

	rv |= fake_dev("2-1", stick, sizeof(stick) / sizeof(stick[0]));
	rv |= fake("bus/usb/devices/2-1/2-1:1.0/host0/target0:0:0/0:0:0:0/"
	    "block/sda/sda1", NULL);
	rv |= fake_link("bus/usb/devices/2-1/driver",
	    "../../../bus/usb/drivers/usb");
	rv |= fake_link("bus/usb/devices/2-1/2-1:1.0/driver",
	    "../../../../bus/usb/drivers/usb-storage");
	n = desc_head(b, 112, 0x80);
	n += desc_if(b + n, 0, 0, 0x08);
	rv |= fake_raw("bus/usb/devices/2-1/descriptors", b, n);

	rv |= fake_dev("1-4", wait, sizeof(wait) / sizeof(wait[0]));
	n = desc_head(b, 50, 0xc0);
	n += desc_if(b + n, 0, 0, 0x08);
	n += desc_if(b + n, 1, 0, 0x03);
	n += desc_if(b + n, 1, 1, 0xff);
	rv |= fake_raw("bus/usb/devices/1-4/descriptors", b, n);

	rv |= fake_dev("1-3", probe, sizeof(probe) / sizeof(probe[0]));

	rv |= fake_dev("3-1", dock, sizeof(dock) / sizeof(dock[0]));
	rv |= fake_link("bus/usb/devices/3-1/driver",
	    "../../../bus/usb/drivers/usb");
	rv |= fake("devices/platform/i8042/serio0/input/input1", NULL);
	rv |= fake("class/input/event5", NULL);
	rv |= fake_link("class/input/event5/device", "../../../bus/usb/"
	    "devices/1-2/1-2:1.0/0003:046D:C52B.0001/input/input5");
	rv |= fake("class/input/event1", NULL);
	rv |= fake_link("class/input/event1/device",
	    "../../../devices/platform/i8042/serio0/input/input1");
	for (i = 0; i < F7_DIFS + 2; i++) {
		(void)snprintf(rel, sizeof(rel),
		    "bus/usb/devices/3-1/3-1:1.%d/bInterfaceClass", i);
		rv |= fake(rel, i == 0 ? "02" : "0a");
	}
	if (rv != 0) {
		perror("fake sysfs");
		exit(1);
	}
}

int
main(void)
{
	struct f7_detail	d;
	struct f7_ask		a;
	struct bus_dev_usb	u;
	const char		*tmp = getenv("TMPDIR");
	char			raw[RAW], rm[sizeof(root) + 16];
	bool			ok;
	int			i;

	tally_plan(12);
	(void)snprintf(root, sizeof(root), "%s/test_f7_detail.XXXXXX",
	    tmp != NULL && tmp[0] != '\0' ? tmp : "/var/tmp");
	if (mkdtemp(root) == NULL) {
		perror("mkdtemp");
		return (1);
	}
	fake_box();

	ok = f7_detail_open(&d, "1-2") == 0 && f7_detail_safe(root, "1-2");
	f7_detail_fill(&d, root, takes, 3, false, F7_KEPT);
	ok = ok && has(&d, "port", "1-2") &&
	    has(&d, "id", "046d:c52b") && has(&d, "firmware", "12.10") &&
	    has(&d, "maker", "Logitech") &&
	    has(&d, "product", "USB Receiver") && has(&d, "serial", "-") &&
	    has(&d, "speed", "12 Mb/s  USB 2.00") &&
	    has(&d, "class", "by interface") &&
	    has(&d, "interface 1.0", "human interface  usbhid  "
	    "compositor event5") &&
	    has(&d, "interface 1.1", "human interface  usbhid  event6 "
	    "refused") &&
	    has(&d, "power", "98 mA max") &&
	    lacks(&d, "suspend") &&
	    has(&d, "used by", "dom0: compositor event5, event6 refused") &&
	    has(&d, "state", "accepted") &&
	    has(&d, "remembered", "yes") &&
	    has(&d, "plugged in", "12 min");
	tally_check(ok, "hid: every line, interfaces their driver and node");

	(void)f7_detail_open(&d, "2-1");
	f7_detail_fill(&d, root, NULL, 0, false, F7_KEPT_NONE);
	ok = has(&d, "speed", "5000 Mb/s  USB 3.20") &&
	    has(&d, "interface 1.0", "mass storage  usb-storage  sda") &&
	    has(&d, "power", "896 mA max") &&
	    has(&d, "used by", "dom0: sda") &&
	    has(&d, "remembered", "no") &&
	    has(&d, "plugged in", "1 h 2 min");
	tally_check(ok, "storage: 8 mA units, sda not sda1");

	ok = f7_detail_open(&d, "1-4") == 0 && f7_detail_safe(root, "1-4");
	f7_detail_fill(&d, root, takes, 3, false, F7_KEPT_NONE);
	ok = ok && has(&d, "product", "Disk") &&
	    has(&d, "interface 0", "mass storage  no driver") &&
	    has(&d, "interface 1", "human interface  no driver") &&
	    has(&d, "power", "100 mA max  self-powered") &&
	    has(&d, "used by", "none") &&
	    has(&d, "state", "blocked") &&
	    has(&d, "plugged in", "-");
	for (i = 0; i < d.n; i++)
		ok = strstr(d.l[i], "vendor's own") == NULL && ok;
	f7_detail_fill(&d, root, takes, 3, true, F7_KEPT_NONE);
	ok = has(&d, "state", "removed") && ok;
	tally_check(ok, "blocked: interfaces from descriptors, alternate 0; "
	    "removed");

	ok = f7_detail_open(&d, "1-3") == 0 && !f7_detail_safe(root, "1-3");
	f7_detail_fill(&d, root, NULL, 0, false, F7_KEPT_UNREAD);
	ok = ok && has(&d, "maker", "not read: driver starts") &&
	    has(&d, "product", "not read: driver starts") &&
	    has(&d, "serial", "not read: driver starts") &&
	    has(&d, "class", "human interface") &&
	    has(&d, "interface 1.0", "human interface  no driver") &&
	    has(&d, "used by", "none") &&
	    has(&d, "remembered", "not read: driver starts") &&
	    has(&d, "power", "-");
	tally_check(ok, "probing: no string read, no stamp asked");

	(void)f7_detail_open(&d, "3-1");
	f7_detail_fill(&d, root, NULL, 0, false, F7_KEPT_NONE);
	ok = has(&d, "class", "miscellaneous") &&
	    has(&d, "interface 1.0", "communications  no driver") &&
	    has(&d, "interface 1.7", "cdc data  no driver") &&
	    lacks(&d, "interface 1.8") && has(&d, "", "and 2 more") &&
	    has(&d, "product", "Dock with a very long product name that goes "
	    PANEL_CUT);
	tally_check(ok, "many: past F7_DIFS counted, product cut");

	ok = f7_detail_open(&d, "1-2:1.0") == -1 &&
	    f7_detail_open(&d, "usb1") == -1 &&
	    f7_detail_open(&d, "../1-2") == -1 &&
	    f7_detail_open(&d, "1-2/x") == -1 &&
	    f7_detail_open(&d, "") == -1 && d.port[0] == '\0' &&
	    !f7_detail_safe(root, "../1-2") &&
	    f7_detail_open(&d, "1-2.4.1") == 0;
	tally_check(ok, "ports: a device's only");

	(void)f7_detail_open(&d, "1-9");
	f7_detail_fill(&d, root, NULL, 0, false, F7_KEPT_NONE);
	ok = d.n == 1 && has(&d, "port", "1-9  gone");
	tally_check(ok, "gone: said");

	ok = true;
	(void)f7_detail_open(&d, "1-2");
	f7_detail_fill(&d, root, takes, 3, false, F7_KEPT);
	f7_detail_line(&d, 0, raw, sizeof(raw));
	ok = raw[0] == '\0';
	for (i = 1; i <= d.n + 1; i++) {
		f7_detail_line(&d, i, raw, sizeof(raw));
		ok = (i <= d.n ? raw[0] != '\0' : raw[0] == '\0') &&
		    label_ok(raw) && ok;
	}
	(void)f7_detail_open(&d, "1-3");
	f7_detail_fill(&d, root, NULL, 0, false, F7_KEPT_UNREAD);
	for (i = 0; i < d.n; i++)
		ok = label_ok(d.l[i]) && ok;
	tally_check(ok, "words: labels, within width, line 0 the keys line's");

	ok = strcmp(f7_class(0x03), "human interface") == 0 &&
	    strcmp(f7_class(0x08), "mass storage") == 0 &&
	    strcmp(f7_class(0x42), "unknown") == 0;
	tally_check(ok, "class: names, unknown past them");

	ok = f7_ask_fill(&a, root, "2-1", 0x07815583, NULL, 0, false) == 0 &&
	    !a.accept && a.id == 0x07815583 &&
	    strcmp(a.p.ask, "Remove USB device 2-1?") == 0 &&
	    strcmp(a.p.body[0], "0781:5583  mass storage") == 0 &&
	    strcmp(a.p.body[1], "says: SanDisk Ultra Fit") == 0 &&
	    strcmp(a.p.body[2], "Stops: sda") == 0 && a.p.body[3] == NULL &&
	    a.p.caution != NULL &&
	    strcmp(a.p.caution, "unmount its disk first") == 0 &&
	    strcmp(a.p.key, "y") == 0 && strcmp(a.p.label, "remove") == 0;
	ok = f7_ask_fill(&a, root, "1-4", 0x12345678, takes, 3, true) == 0 &&
	    a.accept && strcmp(a.p.ask, "Accept USB device 1-4?") == 0 &&
	    strcmp(a.p.body[0], "1234:5678  mass storage, human interface, "
	    "vendor's own") == 0 && strcmp(a.p.body[1], "says: Disk") == 0 &&
	    a.p.caution != NULL &&
	    strcmp(a.p.caution, "a false keyboard can type commands") == 0 &&
	    a.p.body[2] == NULL &&
	    strcmp(a.p.label, "accept") == 0 && ok;
	/* Nothing of it in use: no Stops line. */
	ok = f7_ask_fill(&a, root, "1-3", 0x12345678, NULL, 0, false) == 0 &&
	    a.p.body[0] != NULL && (a.p.body[1] == NULL ||
	    strncmp(a.p.body[1], "says: ", 6) == 0) && a.p.body[2] == NULL &&
	    ok;
	ok = f7_ask_fill(&a, root, "1-9", 1, NULL, 0, false) == -1 && ok;
	for (i = 0; ok && i < PANEL_POPUP_BODY && a.p.body[i] != NULL; i++)
		ok = strchr(a.p.body[i], '(') == NULL &&
		    strstr(a.p.body[i], " r scan") == NULL;
	tally_check(ok, "popups: remove a disk, accept a keyboard, remove one "
	    "not in use, one gone");

	/* dev.vm's device, from its record: none of sysfs's lines. */
	memset(&u, 0, sizeof(u));
	(void)strlcpy(u.port, "1-1", sizeof(u.port));
	for (i = 0; i < BUS_DEV_ATTRS; i++)
		(void)strlcpy(u.attr[i], (const char *[]){ "0627", "0001",
		    "0111", "00", "00", "00" }[i], sizeof(u.attr[i]));
	(void)strlcpy(u.str[BUS_DEV_MAKER], "QEMU", sizeof(u.str[0]));
	(void)strlcpy(u.str[BUS_DEV_NAME], "QEMU USB Keyboard",
	    sizeof(u.str[0]));
	(void)f7_detail_open(&d, "1-1");
	f7_detail_fill_vm(&d, &u, false, F7_KEPT_NONE);
	ok = has(&d, "port", "1-1  in dev.vm") && has(&d, "id", "0627:0001") &&
	    has(&d, "firmware", "1.11") && has(&d, "maker", "QEMU") &&
	    has(&d, "product", "QEMU USB Keyboard") && has(&d, "serial", "-") &&
	    has(&d, "class", "by interface") && has(&d, "state", "blocked") &&
	    has(&d, "remembered", "no") && lacks(&d, "speed") &&
	    lacks(&d, "used by") && lacks(&d, "plugged in");
	f7_detail_fill_vm(&d, NULL, false, F7_KEPT);
	ok = ok && d.n == 1 && has(&d, "port", "1-1  gone");
	f7_ask_fill_vm(&a, &u, 0x06270001, true);
	ok = ok && strcmp(a.p.ask, "Accept USB device 1-1?") == 0 &&
	    strcmp(a.p.body[0], "0627:0001  by interface  in dev.vm") == 0 &&
	    strcmp(a.p.body[1], "says: QEMU QEMU USB Keyboard") == 0 &&
	    a.p.body[2] == NULL && a.p.caution != NULL &&
	    strcmp(a.p.caution, "a false keyboard can type commands") == 0;
	u.authorized = 1;
	(void)strlcpy(u.attr[BUS_DEV_CLASS], "08", sizeof(u.attr[0]));
	f7_ask_fill_vm(&a, &u, 0x06270001, false);
	ok = ok && strcmp(a.p.ask, "Remove USB device 1-1?") == 0 &&
	    strcmp(a.p.body[0], "0627:0001  mass storage  in dev.vm") == 0 &&
	    a.p.caution != NULL &&
	    strcmp(a.p.caution, "unmount its disk first") == 0;
	tally_check(ok, "dev.vm: a device's lines from its record, one gone, "
	    "its accept a keyboard's, a disk's remove");

	f7_input_port(root, "event5", raw, sizeof(raw));
	ok = strcmp(raw, "1-2") == 0;
	f7_input_port(root, "event1", raw, sizeof(raw));
	ok = strcmp(raw, "-") == 0 && ok;
	f7_input_port(root, "../event5", raw, sizeof(raw));
	ok = strcmp(raw, "-") == 0 && ok;
	tally_check(ok, "inputs: USB port through sysfs, else -");

	(void)snprintf(rm, sizeof(rm), "rm -rf -- '%s'", root);
	if (system(rm) != 0)
		tally_detail("%s left", root);
	return (tally_done());
}
