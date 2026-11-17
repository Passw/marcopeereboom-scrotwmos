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
 * swmtool vm top's numbers and its screen, and list's uptime: /proc's
 * lines read, the rates worked out, the rows and the frame written.  No
 * reads and no clock here: vm_top.c gives each its bytes and its times,
 * and regress feeds it recorded ones (test_vm_top).  Sizes are
 * humanize_number(3)'s, libcompat's copy of libbsd's.
 */

#include "installer/vm.h"
#include "lib/libcompat/humanize_number.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * The columns: state, CPU%, RSS, the disk's rates and the net's; uptime
 * last, as long.
 */
#define VT_STATE_W	5
#define VT_CPU_W	5
#define VT_SIZE_W	4	/* humanize_number's, its len 5 */
#define VT_RATE_W	7	/* "write/s" */
#define VT_NET_W	4	/* "rx/s", a size */
#define VT_UP_W		8	/* "9999d23h" */
/* Past the name to uptime: the columns and their spaces. */
#define VT_MID_W	(VT_STATE_W + VT_CPU_W + VT_SIZE_W + 2 * VT_RATE_W + \
			    2 * VT_NET_W + 8)
/* A name 80 columns hold whole: one longer cut, "~" its last. */
#define VT_NAME_FIT	(80 - VT_MID_W - VT_UP_W)

void
vm_uptime_str(char *b, size_t n, time_t secs)
{
	if (secs < 0)
		secs = 0;
	if (secs < 60)
		(void)snprintf(b, n, "%llds", (long long)secs);
	else if (secs < 3600)
		(void)snprintf(b, n, "%lldm", (long long)secs / 60);
	else if (secs < 86400)
		(void)snprintf(b, n, "%lldh%lldm", (long long)secs / 3600,
		    (long long)secs % 3600 / 60);
	else
		(void)snprintf(b, n, "%lldd%lldh", (long long)secs / 86400,
		    (long long)secs % 86400 / 3600);
}

/* A field of digits at p (end e), into *v; past it.  0, or -1. */
static int
digits(const char **p, const char *e, uint64_t *v)
{
	const char	*s = *p;

	*v = 0;
	while (*p < e && **p >= '0' && **p <= '9') {
		if (*v > (UINT64_MAX - 9) / 10)
			return (-1);
		*v = *v * 10 + (uint64_t)(**p - '0');
		(*p)++;
	}
	return (*p > s ? 0 : -1);
}

int
vt_proc_stat(const char *buf, size_t len, uint64_t *cpu, uint64_t *start)
{
	const char	*p, *e = buf + len;
	uint64_t	 v, utime = 0;
	int		 f;

	/* comm may hold ')' and spaces: the fields start after the last. */
	for (p = e; p > buf && p[-1] != ')'; p--)
		;
	if (p == buf)
		return (-1);
	/* Field 3, state, then 4 on: utime 14, stime 15, starttime 22. */
	for (f = 3; f <= 22; f++) {
		if (p >= e || *p != ' ')
			return (-1);
		p++;
		if (f == 3) {
			if (p >= e || *p == ' ')
				return (-1);
			p++;
			continue;
		}
		if (p < e && *p == '-')		/* a signed field's sign */
			p++;
		if (digits(&p, e, &v) != 0)
			return (-1);
		if (f == 14)
			utime = v;
		else if (f == 15)
			*cpu = utime + v;
		else if (f == 22)
			*start = v;
	}
	return (0);
}

int
vt_proc_rss(const char *buf, size_t len, uint64_t *rss)
{
	const char	*p = buf, *e = buf + len, *nl;
	uint64_t	 kb;

	while (p < e) {
		if ((size_t)(e - p) > 6 && memcmp(p, "VmRSS:", 6) == 0) {
			p += 6;
			while (p < e && (*p == ' ' || *p == '\t'))
				p++;
			if (digits(&p, e, &kb) != 0 || kb > UINT64_MAX / 1024 ||
			    (size_t)(e - p) < 3 || memcmp(p, " kB", 3) != 0)
				return (-1);
			*rss = kb * 1024;
			return (0);
		}
		if ((nl = memchr(p, '\n', (size_t)(e - p))) == NULL)
			break;
		p = nl + 1;
	}
	return (-1);
}

int
vt_cg_cpu(const char *buf, size_t len, uint64_t *usec)
{
	const char	*p = buf, *e = buf + len, *nl;

	while (p < e) {
		if ((size_t)(e - p) > 11 && memcmp(p, "usage_usec ", 11) == 0) {
			p += 11;
			return (digits(&p, e, usec) == 0 && (p == e ||
			    *p == '\n') ? 0 : -1);
		}
		if ((nl = memchr(p, '\n', (size_t)(e - p))) == NULL)
			break;
		p = nl + 1;
	}
	return (-1);
}

/* One "key=N" field of io.stat's at p (line end e) into *sum: 0 or -1. */
static int
io_field(const char **p, const char *e, const char *key, uint64_t *sum)
{
	size_t		k = strlen(key);
	uint64_t	v;

	if ((size_t)(e - *p) <= k || memcmp(*p, key, k) != 0)
		return (1);
	*p += k;
	if (digits(p, e, &v) != 0 || *sum > UINT64_MAX - v)
		return (-1);
	*sum += v;
	return (0);
}

int
vt_cg_io(const char *buf, size_t len, uint64_t *rd, uint64_t *wr)
{
	const char	*p, *e = buf + len, *nl;
	uint64_t	 r = 0, w = 0;

	/* A line a device: "maj:min rbytes=N wbytes=N rios=N ...". */
	for (p = buf; p < e; p = nl + 1) {
		if ((nl = memchr(p, '\n', (size_t)(e - p))) == NULL)
			return (-1);	/* a last line cut short */
		while (p < nl) {
			if (*p++ != ' ')
				continue;
			if (io_field(&p, nl, "rbytes=", &r) < 0 ||
			    io_field(&p, nl, "wbytes=", &w) < 0)
				return (-1);
		}
	}
	*rd = r;
	*wr = w;
	return (0);
}

int64_t
vt_cpu10(uint64_t c0, int64_t ms0, uint64_t c1, int64_t ms1, long hz)
{
	uint64_t	d;

	if (ms1 <= ms0 || c1 < c0 || hz <= 0)
		return (-1);
	d = c1 - c0;
	if (d > UINT64_MAX / 1000000)
		return (-1);
	/* ticks/hz seconds over (ms1 - ms0)/1000 seconds, in tenths of %. */
	return ((int64_t)((d * 1000000 + (uint64_t)(hz * (ms1 - ms0)) / 2) /
	    (uint64_t)(hz * (ms1 - ms0))));
}

int64_t
vt_rate(uint64_t b0, int64_t ms0, uint64_t b1, int64_t ms1)
{
	uint64_t	d;

	if (ms1 <= ms0 || b1 < b0)
		return (-1);
	d = b1 - b0;
	if (d > (uint64_t)INT64_MAX / 1000)
		return (-1);
	return ((int64_t)(d * 1000 / (uint64_t)(ms1 - ms0)));
}

int
vt_fdinfo_iff(const char *buf, size_t len, char *ifn, size_t n)
{
	const char	*p = buf, *e = buf + len, *s, *nl;
	size_t		 w;

	while (p < e) {
		if ((nl = memchr(p, '\n', (size_t)(e - p))) == NULL)
			nl = e;
		if ((size_t)(nl - p) > 4 && memcmp(p, "iff:", 4) == 0) {
			for (s = p + 4; s < nl && (*s == ' ' || *s == '\t'); s++)
				;
			w = (size_t)(nl - s);
			/* A name sysfs has: no '/' or space, not "." or "..". */
			if (w == 0 || w >= n || memchr(s, '/', w) != NULL ||
			    memchr(s, ' ', w) != NULL || (s[0] == '.' &&
			    (w == 1 || (w == 2 && s[1] == '.'))))
				return (-1);
			memcpy(ifn, s, w);
			ifn[w] = '\0';
			return (0);
		}
		p = nl + 1;
	}
	return (-1);
}

int64_t
vt_uptime(uint64_t start, int64_t boot_ms, long hz)
{
	int64_t	s;

	if (hz <= 0 || boot_ms < 0 || start > (uint64_t)INT64_MAX / 1000)
		return (-1);
	s = (int64_t)(start * 1000 / (uint64_t)hz);
	return (boot_ms >= s ? (boot_ms - s) / 1000 : 0);
}

/* A size, or "-": humanize_number's, B K M G, as many as fit 4 places. */
static void
size_str(char *b, size_t n, int64_t v)
{
	if (v < 0 || humanize_number(b, n < VT_SIZE_W + 1 ? n : VT_SIZE_W + 1,
	    v, "", HN_AUTOSCALE, HN_DECIMAL | HN_NOSPACE | HN_B) < 0)
		(void)snprintf(b, n, "-");
}

void
vt_header(char *b, size_t n, int namew, const char *mem)
{
	(void)snprintf(b, n, "%-*s %-*s %*s %*s %*s %*s %*s %*s %s", namew,
	    "name", VT_STATE_W, "state", VT_CPU_W, "cpu%", VT_SIZE_W, mem,
	    VT_RATE_W, "read/s", VT_RATE_W, "write/s", VT_NET_W, "rx/s",
	    VT_NET_W, "tx/s", "uptime");
}

void
vt_row(char *b, size_t n, const struct vt_view *v, int namew)
{
	char	cpu[24], mem[8], rd[8], wr[8], rx[8], tx[8], up[32];
	char	nm[VM_NAME_MAX + 1];

	if (v->cpu10 < 0)
		(void)snprintf(cpu, sizeof(cpu), "-");
	else if (v->cpu10 < 10000)
		(void)snprintf(cpu, sizeof(cpu), "%lld.%lld",
		    (long long)v->cpu10 / 10, (long long)v->cpu10 % 10);
	else
		(void)snprintf(cpu, sizeof(cpu), "%lld",
		    (long long)v->cpu10 / 10);
	size_str(mem, sizeof(mem), v->mem);
	size_str(rd, sizeof(rd), v->rd);
	size_str(wr, sizeof(wr), v->wr);
	size_str(rx, sizeof(rx), v->rx);
	size_str(tx, sizeof(tx), v->tx);
	if (v->up < 0)
		(void)snprintf(up, sizeof(up), "-");
	else
		vm_uptime_str(up, sizeof(up), (time_t)v->up);
	(void)strlcpy(nm, v->name, sizeof(nm));
	if (namew >= 2 && namew <= VM_NAME_MAX && strlen(nm) > (size_t)namew) {
		nm[namew - 1] = '~';
		nm[namew] = '\0';
	}
	(void)snprintf(b, n, "%-*s %-*s %*s %*s %*s %*s %*s %*s %s", namew,
	    nm, VT_STATE_W, v->state == VM_UP ? "up" :
	    v->state == VM_TEMP ? "temp" : v->state == VM_UNKNOWN ? "?" :
	    "down", VT_CPU_W, cpu, VT_SIZE_W, mem, VT_RATE_W, rd, VT_RATE_W, wr,
	    VT_NET_W, rx, VT_NET_W, tx, up);
}

int
vt_scroll(int sel, int top, int n, int avail)
{
	if (avail <= 0 || n <= 0)
		return (0);
	if (sel < top)
		top = sel;
	if (sel >= top + avail)
		top = sel - avail + 1;
	if (top > n - avail)
		top = n - avail;
	return (top < 0 ? 0 : top);
}

size_t
vt_screen_cap(int cols, int lines)
{
	if (cols < 1)
		cols = 1;
	if (lines < 1)
		lines = 1;
	/* Each line: cols, the reverse on and off, "\033[K\r\n". */
	return ((size_t)lines * ((size_t)cols + 16) + 16);
}

/* One line, cut to cols, cleared to its end; reversed: padded to cols. */
static int
put_line(char *out, size_t cap, size_t *at, const char *s, int cols,
    int rev, int last)
{
	size_t	n = strlen(s);
	int	r;

	if (n > (size_t)cols)
		n = (size_t)cols;
	r = snprintf(out + *at, cap - *at, "%s%.*s%*s%s\033[K%s",
	    rev ? "\033[7m" : "", (int)n, s, rev ? cols - (int)n : 0, "",
	    rev ? "\033[m" : "", last ? "" : "\r\n");
	if (r < 0 || (size_t)r >= cap - *at)
		return (-1);
	*at += (size_t)r;
	return (0);
}

ssize_t
vt_screen(char *out, size_t cap, const struct vt_view *v, int n, int sel,
    int top, int cols, int lines, const char *mem, const char *status)
{
	char	line[512];
	size_t	at = 0, w;
	int	i, namew = 4, avail, fit;

	if (cols < 1)
		cols = 1;
	if (lines < 1)
		lines = 1;
	if (cap < 4)
		return (-1);
	for (i = 0; i < n; i++)
		if ((w = strlen(v[i].name)) > (size_t)namew)
			namew = (int)w;
	/* Uptime whole on 80 columns; a wider screen, longer names. */
	if ((fit = cols - VT_MID_W - VT_UP_W) < VT_NAME_FIT)
		fit = VT_NAME_FIT;
	if (namew > fit)
		namew = fit;
	memcpy(out, "\033[H", 3);
	at = 3;
	/* The header, the rows, the status: as many as there are lines. */
	if (lines > 1) {
		vt_header(line, sizeof(line), namew, mem);
		if (put_line(out, cap, &at, line, cols, 0, 0) != 0)
			return (-1);
	}
	avail = lines > 2 ? lines - 2 : 0;
	for (i = top; i < n && i < top + avail; i++) {
		vt_row(line, sizeof(line), &v[i], namew);
		if (put_line(out, cap, &at, line, cols, i == sel, 0) != 0)
			return (-1);
	}
	/* Rows fewer than lines: the status at the bottom all the same. */
	for (; i < top + avail; i++)
		if (put_line(out, cap, &at, "", cols, 0, 0) != 0)
			return (-1);
	if (put_line(out, cap, &at, status, cols, 0, 1) != 0)
		return (-1);
	if (cap - at < 4)
		return (-1);
	memcpy(out + at, "\033[J", 3);
	at += 3;
	out[at] = '\0';
	return ((ssize_t)at);
}

int
vt_key(struct vt_esc *e, unsigned char c, int64_t now)
{
	int	final = c >= 0x40 && c <= 0x7e;

	/* An escape left waiting past VT_ESC_MS: a bare Esc, dropped. */
	if (e->st != VT_ESC_NONE && now - e->at > VT_ESC_MS)
		e->st = VT_ESC_NONE;
	switch (e->st) {
	case VT_ESC_ESC:
		e->st = VT_ESC_NONE;
		if (c == '[' || c == 'O') {
			e->st = c == '[' ? VT_ESC_CSI : VT_ESC_SS3;
			e->at = now;
			return (0);
		}
		break;		/* a bare Esc, then this key */
	case VT_ESC_CSI:
		if (c >= 0x20 && c <= 0x3f) {	/* its parameters */
			e->at = now;
			return (0);
		}
		/* FALLTHROUGH */
	case VT_ESC_SS3:
		e->st = VT_ESC_NONE;
		if (final)
			return (c == 'A' ? VT_KEY_UP : c == 'B' ? VT_KEY_DOWN :
			    0);
		break;		/* no sequence's: this key */
	case VT_ESC_NONE:
		break;
	}
	if (c == 0x1b) {
		e->st = VT_ESC_ESC;
		e->at = now;
		return (0);
	}
	return (c);
}
