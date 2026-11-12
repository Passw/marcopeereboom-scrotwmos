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
 * wl_f7.c -- F7's USB device detail (wl_panel.c): Enter on a
 * USB row, a label a line, from sysfs.  Every file read here but the
 * three strings is one the kernel answers without the device's lock;
 * the bus power is the raw descriptors', not bMaxPower's (which locks).
 * The strings (manufacturer, product, serial) lock it: read only while
 * no probe can hold it (f7_detail_safe).  Nothing is followed but the
 * device's own directories: a node is a real directory under an
 * interface, never a link.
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
#define F7_HOLD		96	/* who has it: its nodes, cut with ~ */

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

/* d's next line: its label, then its text printf-style, a ~ where cut. */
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
		d->l[d->n][F7_DCOLS - 2] = '~';
	d->n++;
}

/* s onto buf, ", " between; a ~ once it is full. */
static void
f7_cat(char *buf, size_t len, const char *s)
{
	size_t	n = strlen(buf);

	if (n > 0 && buf[n - 1] == '~')
		return;
	if (snprintf(buf + n, len - n, "%s%s", n > 0 ? ", " : "", s) >=
	    (int)(len - n) && len >= 2) {
		buf[len - 2] = '~';
		buf[len - 1] = '\0';
	}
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
		(void)snprintf(label, sizeof(label), "if %.7s",
		    name[i] + plen + 1);
		f7_dadd(d, label, "%02lx %s  %s%s%s", strtoul(v, NULL, 16),
		    v[0] != '\0' ? f7_class((unsigned int)strtoul(v, NULL,
		    16)) : "unknown", drv[0] != '\0' ? drv : "no driver",
		    nodes[0] != '\0' ? "  " : "", nodes);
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
			(void)snprintf(label, sizeof(label), "if %u",
			    db[o + 2]);
			f7_dadd(d, label, "%02x %s  not bound", db[o + 5],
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
	char		dev[PATH_MAX], v[16], w[16], s[F7_DSTR + 2];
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
	f7_dread(dev, "busnum", v, sizeof(v));
	f7_dread(dev, "devnum", w, sizeof(w));
	f7_dadd(d, "port", "%s  bus %s  device %s", d->port,
	    v[0] != '\0' ? v : "-", w[0] != '\0' ? w : "-");
	f7_dread(dev, "idVendor", v, sizeof(v));
	f7_dread(dev, "idProduct", w, sizeof(w));
	f7_dadd(d, "ids", "%04lx:%04lx", strtoul(v, NULL, 16) & 0xffff,
	    strtoul(w, NULL, 16) & 0xffff);
	f7_dread(dev, "bcdDevice", v, sizeof(v));
	f7_dadd(d, "firmware", "%lx.%02lx", strtoul(v, NULL, 16) >> 8 & 0xff,
	    strtoul(v, NULL, 16) & 0xff);
	for (k = 0; k < sizeof(str) / sizeof(str[0]); k++) {
		if (!safe) {
			f7_dadd(d, str[k][1], "not read: probing");
			continue;
		}
		f7_dread(dev, str[k][0], s, sizeof(s));
		if (strlen(s) > F7_DSTR) {
			s[F7_DSTR - 1] = '~';	/* cut */
			s[F7_DSTR] = '\0';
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
	f7_dadd(d, "class", "%02lx %s", cls, cls == 0x00 ? "by interface" :
	    f7_class((unsigned int)cls));
	hold[0] = '\0';
	k = (size_t)f7_ifaces(d, dev, take, ntake, hold, sizeof(hold));
	f7_desc(d, dev, ss, k == 0, &ma, &self);
	if (ma >= 0)
		f7_dadd(d, "power", "%d mA max%s", ma, self ?
		    "  self-powered" : "");
	else
		f7_dadd(d, "power", "-");
	f7_dread(dev, "power/control", v, sizeof(v));
	f7_dread(dev, "power/runtime_status", w, sizeof(w));
	f7_dread(dev, "power/autosuspend_delay_ms", s, sizeof(s));
	if (strcmp(v, "auto") == 0)
		f7_dadd(d, "suspend", "auto  %s ms  %s", s[0] != '\0' ? s :
		    "-", w[0] != '\0' ? w : "-");
	else
		f7_dadd(d, "suspend", "%s  %s", v[0] != '\0' ? "off" : "-",
		    w[0] != '\0' ? w : "-");
	f7_driver(dev, drv, sizeof(drv));
	f7_dadd(d, "held by", "%s%s%s", hold[0] != '\0' || drv[0] != '\0' ?
	    "dom0" : "none", hold[0] != '\0' ? ": " : "", hold);
	f7_dadd(d, "state", "%s", removed && waiting ? "removed" : waiting ?
	    "waiting: no driver" : "authorized");
	f7_dadd(d, "record", "%s", kept == F7_KEPT ? "stamp kept" :
	    kept == F7_KEPT_NONE ? "no stamp" : "not read: probing");
	f7_dread(dev, "power/connected_duration", v, sizeof(v));
	ms = strtoul(v, NULL, 10) / 1000;
	if (v[0] != '\0')
		f7_dadd(d, "connected", "%lu:%02lu:%02lu", ms / 3600,
		    ms % 3600 / 60, ms % 60);
	else
		f7_dadd(d, "connected", "-");
}

void
f7_detail_line(const struct f7_detail *d, int idx, char *raw, size_t len)
{
	raw[0] = '\0';
	if (idx == 0)
		(void)snprintf(raw, len, "Esc: usb");
	else if (idx >= 1 && idx - 1 < d->n)
		(void)strlcpy(raw, d->l[idx - 1], len);
}
