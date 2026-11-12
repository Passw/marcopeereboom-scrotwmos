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
 *   hid      a receiver: port, bus, device, ids, firmware, strings, speed,
 *            class by interface, each interface its class, driver and
 *            event node (compositor's, or refused), power from the
 *            descriptors, autosuspend, held by dom0, stamp, connected
 *   storage  a SuperSpeed stick: 8 mA units, sda not its partition,
 *            autosuspend off, no serial
 *   waiting  unauthorized: interfaces from the descriptors (alternate 0
 *            alone), not bound, held by none; removed when F7 put it out
 *   probing  authorized, no driver yet: strings not read, nor its stamp
 *   many     interfaces past F7_DIFS counted; a long product cut
 *   ports    a port only: an interface, a root hub, "..", "" refused;
 *            one gone says so
 *   words    labels only, every line within F7's width, the foot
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

	(void)snprintf(line, sizeof(line), "  %-*s %s", F7_DLABEL, label,
	    want);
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

	(void)snprintf(pre, sizeof(pre), "  %-*s ", F7_DLABEL, label);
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
	const char		*tmp = getenv("TMPDIR");
	char			raw[RAW], rm[sizeof(root) + 16];
	bool			ok;
	int			i;

	tally_plan(9);
	(void)snprintf(root, sizeof(root), "%s/test_f7_detail.XXXXXX",
	    tmp != NULL && tmp[0] != '\0' ? tmp : "/var/tmp");
	if (mkdtemp(root) == NULL) {
		perror("mkdtemp");
		return (1);
	}
	fake_box();

	ok = f7_detail_open(&d, "1-2") == 0 && f7_detail_safe(root, "1-2");
	f7_detail_fill(&d, root, takes, 3, false, F7_KEPT);
	ok = ok && has(&d, "port", "1-2  bus 1  device 5") &&
	    has(&d, "ids", "046d:c52b") && has(&d, "firmware", "12.10") &&
	    has(&d, "maker", "Logitech") &&
	    has(&d, "product", "USB Receiver") && has(&d, "serial", "-") &&
	    has(&d, "speed", "12 Mb/s  USB 2.00") &&
	    has(&d, "class", "00 by interface") &&
	    has(&d, "if 1.0", "03 human interface  usbhid  compositor "
	    "event5") &&
	    has(&d, "if 1.1", "03 human interface  usbhid  event6 refused") &&
	    has(&d, "power", "98 mA max") &&
	    has(&d, "suspend", "auto  2000 ms  active") &&
	    has(&d, "held by", "dom0: compositor event5, event6 refused") &&
	    has(&d, "state", "authorized") &&
	    has(&d, "record", "stamp kept") &&
	    has(&d, "connected", "0:12:34");
	tally_check(ok, "hid: every line, interfaces their driver and node");

	(void)f7_detail_open(&d, "2-1");
	f7_detail_fill(&d, root, NULL, 0, false, F7_KEPT_NONE);
	ok = has(&d, "speed", "5000 Mb/s  USB 3.20") &&
	    has(&d, "if 1.0", "08 mass storage  usb-storage  sda") &&
	    has(&d, "power", "896 mA max") &&
	    has(&d, "suspend", "off  active") &&
	    has(&d, "held by", "dom0: sda") &&
	    has(&d, "record", "no stamp") && has(&d, "connected", "1:02:03");
	tally_check(ok, "storage: 8 mA units, sda not sda1, autosuspend off");

	ok = f7_detail_open(&d, "1-4") == 0 && f7_detail_safe(root, "1-4");
	f7_detail_fill(&d, root, takes, 3, false, F7_KEPT_NONE);
	ok = ok && has(&d, "product", "Disk") &&
	    has(&d, "if 0", "08 mass storage  not bound") &&
	    has(&d, "if 1", "03 human interface  not bound") &&
	    has(&d, "power", "100 mA max  self-powered") &&
	    has(&d, "suspend", "-  -") && has(&d, "held by", "none") &&
	    has(&d, "state", "waiting: no driver") &&
	    has(&d, "connected", "-");
	for (i = 0; i < d.n; i++)
		ok = strstr(d.l[i], "vendor's own") == NULL && ok;
	f7_detail_fill(&d, root, takes, 3, true, F7_KEPT_NONE);
	ok = has(&d, "state", "removed") && ok;
	tally_check(ok, "waiting: interfaces from descriptors, alternate 0; "
	    "removed");

	ok = f7_detail_open(&d, "1-3") == 0 && !f7_detail_safe(root, "1-3");
	f7_detail_fill(&d, root, NULL, 0, false, F7_KEPT_UNREAD);
	ok = ok && has(&d, "maker", "not read: probing") &&
	    has(&d, "product", "not read: probing") &&
	    has(&d, "serial", "not read: probing") &&
	    has(&d, "class", "03 human interface") &&
	    has(&d, "if 1.0", "03 human interface  no driver") &&
	    has(&d, "held by", "none") &&
	    has(&d, "record", "not read: probing") && has(&d, "power", "-");
	tally_check(ok, "probing: no string read, no stamp asked");

	(void)f7_detail_open(&d, "3-1");
	f7_detail_fill(&d, root, NULL, 0, false, F7_KEPT_NONE);
	ok = has(&d, "class", "ef miscellaneous") &&
	    has(&d, "if 1.0", "02 communications  no driver") &&
	    has(&d, "if 1.7", "0a cdc data  no driver") &&
	    lacks(&d, "if 1.8") && has(&d, "", "and 2 more") &&
	    has(&d, "product", "Dock with a very long product name that goes"
	    " on~");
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
	ok = strcmp(raw, "Esc: usb") == 0;
	for (i = 1; i <= d.n + 1; i++) {
		f7_detail_line(&d, i, raw, sizeof(raw));
		ok = (i <= d.n ? raw[0] != '\0' : raw[0] == '\0') &&
		    label_ok(raw) && ok;
	}
	(void)f7_detail_open(&d, "1-3");
	f7_detail_fill(&d, root, NULL, 0, false, F7_KEPT_UNREAD);
	for (i = 0; i < d.n; i++)
		ok = label_ok(d.l[i]) && ok;
	tally_check(ok, "words: labels, within width, foot Esc: usb");

	ok = strcmp(f7_class(0x03), "human interface") == 0 &&
	    strcmp(f7_class(0x08), "mass storage") == 0 &&
	    strcmp(f7_class(0x42), "unknown") == 0;
	tally_check(ok, "class: names, unknown past them");

	(void)snprintf(rm, sizeof(rm), "rm -rf -- '%s'", root);
	if (system(rm) != 0)
		tally_detail("%s left", root);
	return (tally_done());
}
