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
 * wl_f7.c -- F7's USB device detail (wl_panel.c): Enter on a USB row, a label
 * a line, from sysfs.  Every file read here but the three strings is one the
 * kernel answers without the device's lock; the bus power is the raw
 * descriptors', not bMaxPower's (which locks).  The strings (manufacturer,
 * product, serial) lock it: read only while no probe can hold it
 * (f7_detail_safe).  Nothing is followed but the device's own directories: a
 * node is a real directory under an interface, never a link.
 */

#include "bin/swm-wl/wl_f7.h"

#include <sys/stat.h>

#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define F7_DESC		4096	/* descriptors read, at most */
#define F7_DEPTH	6	/* an interface's nodes, this deep at most */
#define F7_HOLD		96	/* who has it: its nodes, cut */
#define F7_CUTLEN	(sizeof(PANEL_CUT) - 1)

const char *
f7_class(unsigned int cls)
{
	switch (cls) {
	case 0x01:
		return ("audio");
	case 0x02:
		return ("communications");
	case 0x03:
		return ("human interface");
	case 0x05:
		return ("physical");
	case 0x06:
		return ("image");
	case 0x07:
		return ("printer");
	case 0x08:
		return ("mass storage");
	case 0x09:
		return ("hub");
	case 0x0a:
		return ("cdc data");
	case 0x0b:
		return ("smart card");
	case 0x0d:
		return ("content security");
	case 0x0e:
		return ("video");
	case 0x0f:
		return ("healthcare");
	case 0x10:
		return ("audio/video");
	case 0x11:
		return ("billboard");
	case 0x12:
		return ("usb-c bridge");
	case 0x13:
		return ("bulk display");
	case 0x3c:
		return ("i3c");
	case 0xdc:
		return ("diagnostic");
	case 0xe0:
		return ("wireless");
	case 0xef:
		return ("miscellaneous");
	case 0xfe:
		return ("application");
	case 0xff:
		return ("vendor's own");
	default:
		return ("unknown");
	}
}

/* A device's name: B-P or B-P.P..., digits, no interface's ':'. */
static bool
f7_port_ok(const char *p)
{
	size_t	n = strlen(p);

	return (n > 2 && n <= NAME_MAX && strchr(p, '-') != NULL &&
	    strspn(p, "0123456789-.") == n && p[0] != '-' && p[0] != '.');
}

int
f7_detail_open(struct f7_detail *d, const char *port)
{
	memset(d, 0, sizeof(*d));
	if (!f7_port_ok(port))
		return (-1);
	(void)strlcpy(d->port, port, sizeof(d->port));
	return (0);
}

/* The first line of dir/rel into buf, its newline cut; "" if none. */
static void
f7_dread(const char *dir, const char *rel, char *buf, size_t len)
{
	char	path[PATH_MAX];
	FILE	*f;

	buf[0] = '\0';
	if (snprintf(path, sizeof(path), "%s/%s", dir, rel) >=
	    (int)sizeof(path) || (f = fopen(path, "re")) == NULL)
		return;
	if (fgets(buf, (int)len, f) == NULL)
		buf[0] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
	(void)fclose(f);
}

/* dir/driver's last part into buf; "" if none bound. */
static void
f7_driver(const char *dir, char *buf, size_t len)
{
	char	path[PATH_MAX], to[PATH_MAX];
	char	*p;
	ssize_t	n;

	buf[0] = '\0';
	if (snprintf(path, sizeof(path), "%s/driver", dir) >=
	    (int)sizeof(path) || (n = readlink(path, to, sizeof(to) - 1)) <= 0)
		return;
	to[n] = '\0';
	p = strrchr(to, '/');
	(void)strlcpy(buf, p != NULL ? p + 1 : to, len);
}

bool
f7_detail_safe(const char *sysroot, const char *port)
{
	char	dev[PATH_MAX], v[8];

	if (!f7_port_ok(port) || snprintf(dev, sizeof(dev),
	    "%s/bus/usb/devices/%s", sysroot, port) >= (int)sizeof(dev))
		return (false);
	f7_dread(dev, "authorized", v, sizeof(v));
	if (strcmp(v, "0") == 0)
		return (true);
	f7_driver(dev, v, sizeof(v));
	return (v[0] != '\0');
}

static void	f7_dadd(struct f7_detail *, const char *, const char *, ...)
		    __attribute__((__format__(__printf__, 3, 4)));

/* buf, of len bytes, full: its last bytes PANEL_CUT. */
static void
f7_cut(char *buf, size_t len)
{
	if (len > F7_CUTLEN)
		(void)memcpy(buf + len - 1 - F7_CUTLEN, PANEL_CUT,
		    F7_CUTLEN + 1);
}

/* Whether buf ends in PANEL_CUT. */
static bool
f7_cut_at(const char *buf)
{
	size_t	n = strlen(buf);

	return (n >= F7_CUTLEN && strcmp(buf + n - F7_CUTLEN, PANEL_CUT) == 0);
}

/* d's next line: its label, then its text printf-style, PANEL_CUT where cut. */
static void
f7_dadd(struct f7_detail *d, const char *label, const char *fmt, ...)
{
	va_list	ap;
	int	n, m;

	if (d->n >= F7_DLINES)
		return;
	n = snprintf(d->l[d->n], F7_DCOLS, "  %-*s ", F7_DLABEL, label);
	if (n < 0 || n >= F7_DCOLS)
		return;
	va_start(ap, fmt);
	m = vsnprintf(d->l[d->n] + n, F7_DCOLS - (size_t)n, fmt, ap);
	va_end(ap);
	if (m >= F7_DCOLS - n)
		f7_cut(d->l[d->n], F7_DCOLS);
	d->n++;
}

/* s onto buf, ", " between; PANEL_CUT once it is full. */
static void
f7_cat(char *buf, size_t len, const char *s)
{
	size_t	n = strlen(buf);

	if (f7_cut_at(buf))
		return;
	if (snprintf(buf + n, len - n, "%s%s", n > 0 ? ", " : "", s) >=
	    (int)(len - n))
		f7_cut(buf, len);
}

/* Whether name is pre and digits after it ("event5" of "event"). */
static bool
f7_numbered(const char *name, const char *pre)
{
	size_t	n = strlen(pre);

	return (strncmp(name, pre, n) == 0 && name[n] != '\0' &&
	    strspn(name + n, "0123456789") == strlen(name + n));
}

/*
 * The nodes under dir, depth more at most, onto buf: each input event
 * node, "compositor" before it when the compositor was handed it, or
 * "refused" after; each block device (not its partitions), network
 * interface, sound card, tty and video node.  Real directories only.
 */
static void
f7_nodes(const char *dir, int depth, const struct f7_take *take, int ntake,
    char *buf, size_t len)
{
	static const char *const	 cls[] = { "block", "net", "sound",
		"tty", "video4linux" };
	struct dirent			*de;
	struct stat			 st;
	DIR				*d;
	char				 path[PATH_MAX], one[NAME_MAX + 32];
	const char			*base;
	size_t				 k;
	int				 i;
	bool				 isdir, leaf = false;

	if (depth < 0 || (d = opendir(dir)) == NULL)
		return;
	base = strrchr(dir, '/') != NULL ? strrchr(dir, '/') + 1 : dir;
	for (k = 0; k < sizeof(cls) / sizeof(cls[0]); k++)
		if (strcmp(base, cls[k]) == 0)
			leaf = true;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.' || snprintf(path, sizeof(path),
		    "%s/%s", dir, de->d_name) >= (int)sizeof(path))
			continue;
		isdir = de->d_type == DT_DIR;
		if (de->d_type == DT_UNKNOWN)
			isdir = lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
		if (!isdir)
			continue;
		if (leaf) {
			f7_cat(buf, len, de->d_name);
			continue;
		}
		if (f7_numbered(de->d_name, "event")) {
			for (i = 0; i < ntake && (take[i].gone ||
			    strcmp(take[i].sysname, de->d_name) != 0); i++)
				;
			(void)snprintf(one, sizeof(one), "%s%s%s",
			    i < ntake && !take[i].refused ? "compositor " : "",
			    de->d_name, i < ntake && take[i].refused ?
			    " refused" : "");
			f7_cat(buf, len, one);
			continue;
		}
		f7_nodes(path, depth - 1, take, ntake, buf, len);
	}
	(void)closedir(d);
}

static int
f7_strcmp(const void *a, const void *b)
{
	return (strcmp(*(char *const *)a, *(char *const *)b));
}

/*
 * The interfaces of the active configuration, B-P:C.I, by name: a line
 * each, its class, its driver and its nodes; past F7_DIFS counted.
 * Their nodes and drivers onto hold.  The number found.
 */
static int
f7_ifaces(struct f7_detail *d, const char *dev, const struct f7_take *take,
    int ntake, char *hold, size_t hlen)
{
	struct dirent	*de;
	DIR		*dd;
	char		*name[F7_DLINES], path[PATH_MAX], v[16], drv[64];
	char		 nodes[F7_HOLD], label[NAME_MAX + 4];
	size_t		 plen = strlen(d->port);
	int		 i, n = 0, more = 0;

	if ((dd = opendir(dev)) == NULL)
		return (0);
	while ((de = readdir(dd)) != NULL)
		if (strncmp(de->d_name, d->port, plen) == 0 &&
		    de->d_name[plen] == ':') {
			if (n == F7_DLINES)
				more++;
			else if ((name[n] = strdup(de->d_name)) != NULL)
				n++;
		}
	(void)closedir(dd);
	qsort(name, (size_t)n, sizeof(name[0]), f7_strcmp);
	for (i = 0; i < n; i++) {
		if (snprintf(path, sizeof(path), "%s/%s", dev, name[i]) >=
		    (int)sizeof(path))
			path[0] = '\0';
		f7_dread(path, "bInterfaceClass", v, sizeof(v));
		f7_driver(path, drv, sizeof(drv));
		nodes[0] = '\0';
		f7_nodes(path, F7_DEPTH, take, ntake, nodes, sizeof(nodes));
		if (drv[0] != '\0' && nodes[0] == '\0' &&
		    strstr(hold, drv) == NULL)
			f7_cat(hold, hlen, drv);
		else if (nodes[0] != '\0')
			f7_cat(hold, hlen, nodes);
		if (i >= F7_DIFS) {
			more++;
			free(name[i]);
			continue;
		}
		(void)snprintf(label, sizeof(label), "interface %.4s",
		    name[i] + plen + 1);
		f7_dadd(d, label, "%s  %s%s%s", v[0] != '\0' ?
		    f7_class((unsigned int)strtoul(v, NULL, 16)) : "unknown",
		    drv[0] != '\0' ? drv : "no driver", nodes[0] != '\0' ?
		    "  " : "", nodes);
		free(name[i]);
	}
	if (more > 0)
		f7_dadd(d, "", "and %d more", more);
	return (n);
}

/*
 * The descriptors as the kernel cached them (no lock): its first
 * configuration's bMaxPower and attributes into *ma (milliamps; -1 none)
 * and *self; with no interfaces in sysfs (none configured: waiting), a
 * line each of that configuration's, alternate setting 0, "not bound".
 */
static void
f7_desc(struct f7_detail *d, const char *dev, bool superspeed, bool lines,
    int *ma, bool *self)
{
	unsigned char	db[F7_DESC];
	char		path[PATH_MAX], label[F7_DLABEL + 1];
	size_t		dn, o;
	FILE		*f;
	int		cfg = 0, nif = 0;

	*ma = -1;
	*self = false;
	if (snprintf(path, sizeof(path), "%s/descriptors", dev) >=
	    (int)sizeof(path) || (f = fopen(path, "re")) == NULL)
		return;
	dn = fread(db, 1, sizeof(db), f);
	(void)fclose(f);
	for (o = 18; o + 2 <= dn && db[o] >= 2; o += db[o]) {
		if (db[o + 1] == 0x02 && db[o] >= 9 && o + 9 <= dn) {
			if (cfg++ > 0)
				break;
			*self = (db[o + 7] & 0x40) != 0;
			*ma = db[o + 8] * (superspeed ? 8 : 2);
		} else if (lines && db[o + 1] == 0x04 && db[o] >= 9 &&
		    o + 9 <= dn && db[o + 3] == 0) {
			if (nif++ >= F7_DIFS)
				continue;
			(void)snprintf(label, sizeof(label), "interface %u",
			    db[o + 2]);
			f7_dadd(d, label, "%s  no driver",
			    f7_class(db[o + 5]));
		}
	}
	if (nif > F7_DIFS)
		f7_dadd(d, "", "and %d more", nif - F7_DIFS);
}

void
f7_detail_fill(struct f7_detail *d, const char *sysroot,
    const struct f7_take *take, int ntake, bool removed, int kept)
{
	char		dev[PATH_MAX], v[16], w[16], s[F7_DSTR + 8];
	char		hold[F7_HOLD], drv[16];
	const char	*ver;
	static const char *const	 str[][2] = { { "manufacturer",
		"maker" }, { "product", "product" }, { "serial", "serial" } };
	unsigned long	cls, ms;
	size_t		k;
	int		ma;
	bool		safe, waiting, self, ss;

	d->n = 0;
	if (snprintf(dev, sizeof(dev), "%s/bus/usb/devices/%s", sysroot,
	    d->port) >= (int)sizeof(dev) || access(dev, F_OK) != 0) {
		f7_dadd(d, "port", "%s  gone", d->port);
		return;
	}
	f7_dread(dev, "authorized", v, sizeof(v));
	waiting = strcmp(v, "0") == 0;
	safe = f7_detail_safe(sysroot, d->port);
	f7_dadd(d, "port", "%s", d->port);
	f7_dread(dev, "idVendor", v, sizeof(v));
	f7_dread(dev, "idProduct", w, sizeof(w));
	f7_dadd(d, "id", "%04lx:%04lx", strtoul(v, NULL, 16) & 0xffff,
	    strtoul(w, NULL, 16) & 0xffff);
	f7_dread(dev, "bcdDevice", v, sizeof(v));
	f7_dadd(d, "firmware", "%lx.%02lx", strtoul(v, NULL, 16) >> 8 & 0xff,
	    strtoul(v, NULL, 16) & 0xff);
	for (k = 0; k < sizeof(str) / sizeof(str[0]); k++) {
		if (!safe) {
			f7_dadd(d, str[k][1], "not read: driver starts");
			continue;
		}
		f7_dread(dev, str[k][0], s, sizeof(s));
		if (strlen(s) > F7_DSTR) {
			f7_cut(s, F7_DSTR + 1);
		}
		f7_dadd(d, str[k][1], "%s", s[0] != '\0' ? s : "-");
	}
	f7_dread(dev, "speed", v, sizeof(v));
	f7_dread(dev, "version", w, sizeof(w));
	ss = strtoul(v, NULL, 10) >= 5000;
	ver = w + strspn(w, " ");
	f7_dadd(d, "speed", "%s%s  USB %s", v[0] != '\0' ? v : "-",
	    v[0] != '\0' ? " Mb/s" : "", ver[0] != '\0' ? ver : "-");
	f7_dread(dev, "bDeviceClass", v, sizeof(v));
	cls = strtoul(v, NULL, 16);
	f7_dadd(d, "class", "%s", cls == 0x00 ? "by interface" :
	    f7_class((unsigned int)cls));
	hold[0] = '\0';
	k = (size_t)f7_ifaces(d, dev, take, ntake, hold, sizeof(hold));
	f7_desc(d, dev, ss, k == 0, &ma, &self);
	if (ma >= 0)
		f7_dadd(d, "power", "%d mA max%s", ma, self ?
		    "  self-powered" : "");
	else
		f7_dadd(d, "power", "-");
	f7_driver(dev, drv, sizeof(drv));
	f7_dadd(d, "used by", "%s%s%s", hold[0] != '\0' || drv[0] != '\0' ?
	    "dom0" : "none", hold[0] != '\0' ? ": " : "", hold);
	f7_dadd(d, "state", "%s", removed && waiting ? "removed" : waiting ?
	    "blocked" : "accepted");
	f7_dadd(d, "remembered", "%s", kept == F7_KEPT ? "yes" :
	    kept == F7_KEPT_NONE ? "no" : "not read: driver starts");
	f7_dread(dev, "power/connected_duration", v, sizeof(v));
	ms = strtoul(v, NULL, 10) / 1000;
	if (v[0] == '\0')
		f7_dadd(d, "plugged in", "-");
	else if (ms >= 3600)
		f7_dadd(d, "plugged in", "%lu h %lu min", ms / 3600,
		    ms % 3600 / 60);
	else if (ms >= 60)
		f7_dadd(d, "plugged in", "%lu min", ms / 60);
	else
		f7_dadd(d, "plugged in", "%lu s", ms);
}

void
f7_detail_line(const struct f7_detail *d, int idx, char *raw, size_t len)
{
	raw[0] = '\0';
	if (idx >= 1 && idx - 1 < d->n)
		(void)strlcpy(raw, d->l[idx - 1], len);
}

void
f7_stat_row(char *raw, size_t len, const char *label, const char *value)
{
	(void)snprintf(raw, len, "  %-12s %s", label, value);
}

/*
 * s into col, cut to width with PANEL_CUT and padded to it, as drawn: a
 * UTF-8 sequence one column.  col has room for width + PANEL_CUT.
 */
static const char *
f7_col(char *col, size_t len, const char *s, int width)
{
	size_t	i;
	int	w = 0;

	(void)strlcpy(col, s, len);
	panel_cut(col, len, width);
	for (i = 0; col[i] != '\0'; i++)
		if (((unsigned char)col[i] & 0xc0) != 0x80)
			w++;
	for (; w < width && i + 1 < len; w++)
		col[i++] = ' ';
	col[i] = '\0';
	return (col);
}

/* The inputs' columns: state, kind, port, name; the last cut, not padded. */
#define F7_IN_FMT	"  %-8s  %-8s  %s  %s"
#define F7_COL		64	/* a column's bytes, its cut mark in */

void
f7_in_head(char *raw, size_t len)
{
	char	p[F7_COL];

	(void)snprintf(raw, len, F7_IN_FMT, "input", "kind",
	    f7_col(p, sizeof(p), "port", 8), "name");
}

void
f7_in_row(char *raw, size_t len, const char *state, const char *kind,
    const char *port, const char *name)
{
	char	p[F7_COL], n[F7_COL];

	(void)strlcpy(n, name, sizeof(n));
	panel_cut(n, sizeof(n), 40);
	(void)snprintf(raw, len, F7_IN_FMT, state, kind,
	    f7_col(p, sizeof(p), port, 8), n);
}

/* The USB devices' columns, PANEL_DRILL first on a row. */
#define F7_USB_FMT	"%c %s %-9s  %-8s  %s"

void
f7_usb_head(char *raw, size_t len)
{
	char	p[F7_COL];

	(void)snprintf(raw, len, F7_USB_FMT, ' ', f7_col(p, sizeof(p), "usb",
	    12), "id", "state", "class");
}

void
f7_usb_row(char *raw, size_t len, const char *port, unsigned int vid,
    unsigned int pid, const char *state, const char *cls)
{
	char	id[16], p[F7_COL];

	(void)snprintf(id, sizeof(id), "%04x:%04x", vid & 0xffff,
	    pid & 0xffff);
	(void)snprintf(raw, len, F7_USB_FMT, PANEL_DRILL,
	    f7_col(p, sizeof(p), port, 12), id, state, cls);
}

void
f7_out_head(char *raw, size_t len)
{
	(void)snprintf(raw, len, "  %-12s %-32s %-16s %5s", "output",
	    "make, model", "mode", "scale");
}

void
f7_out_row(char *raw, size_t len, const char *name, const char *what,
    int w, int h, int hz, double scale, bool focus)
{
	(void)snprintf(raw, len, "  %-12.12s %-32.32s %4dx%-4d %3d Hz %5.2f%s",
	    name, what, w, h, hz, scale, focus ? "  focus" : "");
}

void
f7_input_port(const char *sysroot, const char *sysname, char *buf,
    size_t len)
{
	char		path[PATH_MAX], real[PATH_MAX], seg[NAME_MAX + 1];
	const char	*p, *e, *c;
	size_t		n;

	(void)strlcpy(buf, "-", len);
	if (!f7_numbered(sysname, "event") || snprintf(path, sizeof(path),
	    "%s/class/input/%s/device", sysroot, sysname) >=
	    (int)sizeof(path) || realpath(path, real) == NULL)
		return;
	/* Its first B-P:C.I part: the interface, the device's port first. */
	for (p = real; *p != '\0'; p = *e != '\0' ? e + 1 : e) {
		e = p + strcspn(p, "/");
		c = memchr(p, ':', (size_t)(e - p));
		if (c == NULL || (n = (size_t)(c - p)) >= sizeof(seg))
			continue;
		(void)memcpy(seg, p, n);
		seg[n] = '\0';
		if (f7_port_ok(seg)) {
			(void)strlcpy(buf, seg, len);
			return;
		}
	}
}

static const struct panel_key	f7_list_key[] = {
	{ "a", "accept", "accept selected blocked device, asks first",
	    PANEL_S_ROWS | F7_S_SCAN | F7_S_BLOCKED },
	{ "s", "stop scan", "stop scan, F7 stays open", F7_S_SCAN },
	{ "Enter", "open", "open selected USB device: its details",
	    PANEL_S_ROWS },
	{ "r", "scan", "open 30 s scan window: accept blocked devices in it",
	    F7_S_CAN_SCAN },
	{ "d", "remove", "remove selected device: blocks and forgets it, "
	    "asks first", PANEL_S_ROWS | F7_S_ACCEPTED },
};

static const char *const	f7_list_note[] = {
	"blocked: plugged in, no driver until accepted",
	"hotplug on: new devices accepted at once, no scan",
};

/* The list's states: its rows, a scan or none; the detail is its own. */
const struct panel_keys	f7_keys_list = {
	f7_list_key, sizeof(f7_list_key) / sizeof(f7_list_key[0]),
	f7_list_note, sizeof(f7_list_note) / sizeof(f7_list_note[0]),
	PANEL_S_ROWS | PANEL_S_SCROLLS | F7_S_SCAN | F7_S_CAN_SCAN |
	F7_S_BLOCKED | F7_S_ACCEPTED
};
const struct panel_keys	f7_keys_open = { NULL, 0, NULL, 0,
			    PANEL_S_BACK | PANEL_S_SCROLLS };

void
f7_classes(const char *sysroot, const char *port, char *buf, size_t len,
    bool *disk, bool *hid)
{
	unsigned char	db[F7_DESC], seen[32];
	char		dev[PATH_MAX], path[PATH_MAX], v[8];
	unsigned int	cls;
	size_t		dn = 0, o;
	FILE		*f;

	(void)strlcpy(buf, "unknown", len);
	*disk = *hid = false;
	if (!f7_port_ok(port) || snprintf(dev, sizeof(dev),
	    "%s/bus/usb/devices/%s", sysroot, port) >= (int)sizeof(dev))
		return;
	buf[0] = '\0';
	memset(seen, 0, sizeof(seen));
	f7_dread(dev, "bDeviceClass", v, sizeof(v));
	cls = (unsigned int)strtoul(v, NULL, 16);
	if (v[0] != '\0' && cls != 0x00 && cls != 0xef) {
		f7_cat(buf, len, f7_class(cls));
		*disk = cls == 0x08;
		*hid = cls == 0x03;
		return;
	}
	if (snprintf(path, sizeof(path), "%s/descriptors", dev) <
	    (int)sizeof(path) && (f = fopen(path, "re")) != NULL) {
		dn = fread(db, 1, sizeof(db), f);
		(void)fclose(f);
	}
	for (o = 18; o + 2 <= dn && db[o] >= 2; o += db[o]) {
		if (db[o + 1] != 0x04 || db[o] < 9 || o + 9 > dn ||
		    (seen[db[o + 5] / 8] &
		    (1 << db[o + 5] % 8)) != 0)
			continue;
		seen[db[o + 5] / 8] |= (unsigned char)(1 << db[o + 5] % 8);
		f7_cat(buf, len, f7_class(db[o + 5]));
		*disk = *disk || db[o + 5] == 0x08;
		*hid = *hid || db[o + 5] == 0x03;
	}
	if (buf[0] == '\0')
		(void)strlcpy(buf, "unknown", len);
}

int
f7_ask_fill(struct f7_ask *a, const char *sysroot, const char *port,
    uint32_t id, const struct f7_take *take, int ntake, bool accept)
{
	struct f7_detail	 tmp;
	char			 dev[PATH_MAX], cls[96], hold[F7_HOLD];
	char			 maker[F7_DSTR + 8], product[F7_DSTR + 8];
	int			 n;
	bool			 disk, hid;

	memset(a, 0, sizeof(*a));
	if (!f7_port_ok(port) || snprintf(dev, sizeof(dev),
	    "%s/bus/usb/devices/%s", sysroot, port) >= (int)sizeof(dev) ||
	    access(dev, F_OK) != 0)
		return (-1);
	(void)strlcpy(a->port, port, sizeof(a->port));
	a->id = id;
	a->accept = accept;
	f7_classes(sysroot, port, cls, sizeof(cls), &disk, &hid);
	/* Its own words, a BadUSB's choice: only with no probe holding it. */
	maker[0] = product[0] = '\0';
	if (f7_detail_safe(sysroot, port)) {
		f7_dread(dev, "manufacturer", maker, sizeof(maker));
		f7_dread(dev, "product", product, sizeof(product));
		if (strlen(maker) > F7_DSTR)
			f7_cut(maker, F7_DSTR + 1);
		if (strlen(product) > F7_DSTR)
			f7_cut(product, F7_DSTR + 1);
	}
	/* The facts first; its own words marked as its claim. */
	(void)snprintf(a->what, sizeof(a->what), "%04x:%04x  %s", id >> 16,
	    id & 0xffff, cls);
	if (maker[0] != '\0' || product[0] != '\0')
		(void)snprintf(a->says, sizeof(a->says), "says: %s%s%s", maker,
		    maker[0] != '\0' && product[0] != '\0' ? " " : "", product);
	(void)snprintf(a->ask, sizeof(a->ask), "%s USB device %s?",
	    accept ? "Accept" : "Remove", port);
	a->p.ask = a->ask;
	n = 0;
	a->p.body[n++] = a->what;
	if (a->says[0] != '\0')
		a->p.body[n++] = a->says;
	a->p.key = "y";
	if (accept) {
		a->p.body[n++] = "Device gets its driver now.";
		a->p.body[n] =
		    "scrotwmos remembers it: next plug needs no scan.";
		a->p.caution = hid ? "Accept only a device you know. A false "
		    "keyboard can type commands." : NULL;
		a->p.label = "accept";
		return (0);
	}
	hold[0] = '\0';
	tmp.n = 0;
	(void)strlcpy(tmp.port, port, sizeof(tmp.port));
	(void)f7_ifaces(&tmp, dev, take, ntake, hold, sizeof(hold));
	(void)snprintf(a->cost, sizeof(a->cost), "Stops: %s", hold[0] != '\0' ?
	    hold : "nothing in use");
	a->p.body[n++] = "Device stops now. scrotwmos forgets it.";
	a->p.body[n++] = "Kept: device stays plugged in.";
	a->p.body[n++] = "To use it again: scan and accept it.";
	a->p.body[n] = a->cost;
	a->p.caution = disk ? "Unmount its disk first. Unwritten data is "
	    "lost." : NULL;
	a->p.label = "remove";
	return (0);
}
